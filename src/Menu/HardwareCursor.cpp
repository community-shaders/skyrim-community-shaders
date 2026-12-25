#include "PCH.h"

#include "Menu/HardwareCursor.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <mutex>
#include <optional>
#include <utility>

#ifndef DIRECTINPUT_VERSION
#	define DIRECTINPUT_VERSION 0x0800
#endif
#include <dinput.h>

namespace HardwareCursor
{
	namespace
	{
		using Handles = std::array<HCURSOR, ImGuiMouseCursor_COUNT>;

		constexpr int kOff = ImGuiMouseCursor_None - 1;  // the menu shows no cursor; ImGuiMouseCursor_None is a menu cursor that is hidden

		struct Shared
		{
			std::atomic<int> wanted{ kOff };
			std::atomic<HWND> window{ nullptr };
			std::atomic<bool> mouseShared{ false };      // CS made the game's mouse device non-exclusive
			std::atomic<bool> backgroundMouse{ false };  // bBackgroundMouse: the player's own choice of a shared, unconfined mouse
			std::mutex mutex;
			std::optional<Handles> rebuilt;  // the theme's cursors, for the window thread to take
		};

		// The ImGui frame's side.
		struct Frame
		{
			Images images;
			bool dirty = false;
			float scale = 0.0f;
			HWND window = nullptr;
			std::optional<std::chrono::steady_clock::time_point> hiddenSince;
			bool drawn = false;  // the caller draws the cursor, because Windows keeps it hidden
		};

		// The window thread's side.
		struct Window
		{
			Handles handles{};
			bool showing = false;
			HCURSOR gameCursor = nullptr;
			int raised = 0;  // ShowCursor(TRUE) calls to undo
			bool confined = false;
			RECT clip{};        // as Windows took it
			RECT clipBefore{};  // what to go back to
		};

		Shared& GetShared()
		{
			static Shared shared;
			return shared;
		}

		Frame& GetFrame()
		{
			static Frame frame;
			return frame;
		}

		UINT ApplyMessage()
		{
			static const UINT message = RegisterWindowMessageW(L"CommunityShaders.ApplyCursor");
			return message;
		}

		void DestroyAll(const Handles& a_handles)
		{
			for (const auto handle : a_handles)
				if (handle)
					DestroyCursor(handle);
		}

		/** @brief a_image scaled, as BGRA with straight alpha. Colours are weighted by alpha, so clear pixels leave no fringe. */
		std::vector<std::uint8_t> Scale(const Image& a_image, int a_width, int a_height)
		{
			constexpr int kSamples = 4;  // a side, in each pixel: shrinking then averages instead of skipping pixels
			const bool same = a_width == a_image.width && a_height == a_image.height;
			std::vector<std::uint8_t> out(static_cast<std::size_t>(a_width) * a_height * 4);
			const auto texel = [&](int a_x, int a_y) {
				a_x = std::clamp(a_x, 0, a_image.width - 1);
				a_y = std::clamp(a_y, 0, a_image.height - 1);
				return &a_image.pixels[(static_cast<std::size_t>(a_y) * a_image.width + a_x) * 4];
			};
			for (int y = 0; y < a_height; ++y) {
				for (int x = 0; x < a_width; ++x) {
					auto* pixel = &out[(static_cast<std::size_t>(y) * a_width + x) * 4];
					if (same) {
						const auto* source = texel(x, y);
						pixel[0] = source[2];
						pixel[1] = source[1];
						pixel[2] = source[0];
						pixel[3] = source[3];
						continue;
					}
					float sum[4]{};
					for (int sample = 0; sample < kSamples * kSamples; ++sample) {
						const float u = (x + (sample % kSamples + 0.5f) / kSamples) * a_image.width / a_width - 0.5f;
						const float v = (y + (sample / kSamples + 0.5f) / kSamples) * a_image.height / a_height - 0.5f;
						const int left = static_cast<int>(std::floor(u)), top = static_cast<int>(std::floor(v));
						for (int corner = 0; corner < 4; ++corner) {
							const int dx = corner & 1, dy = corner >> 1;
							const float weight = (dx ? u - left : 1.0f - (u - left)) * (dy ? v - top : 1.0f - (v - top));
							const auto* source = texel(left + dx, top + dy);
							const float alpha = weight * source[3];
							for (int channel = 0; channel < 3; ++channel)
								sum[channel] += alpha * source[channel];
							sum[3] += alpha;
						}
					}
					if (sum[3] > 0.0f) {
						pixel[0] = static_cast<std::uint8_t>(std::clamp(sum[2] / sum[3] + 0.5f, 0.0f, 255.0f));
						pixel[1] = static_cast<std::uint8_t>(std::clamp(sum[1] / sum[3] + 0.5f, 0.0f, 255.0f));
						pixel[2] = static_cast<std::uint8_t>(std::clamp(sum[0] / sum[3] + 0.5f, 0.0f, 255.0f));
						pixel[3] = static_cast<std::uint8_t>(std::clamp(sum[3] / (kSamples * kSamples) + 0.5f, 0.0f, 255.0f));
					}
				}
			}
			return out;
		}

		HCURSOR Build(const Image& a_image, float a_scale)
		{
			constexpr int kMaxSize = 256;
			if (a_image.width <= 0 || a_image.height <= 0 || a_image.pixels.size() != static_cast<std::size_t>(a_image.width) * a_image.height * 4)
				return nullptr;
			const float scale = std::min(a_scale, static_cast<float>(kMaxSize) / std::max(a_image.width, a_image.height));
			const int width = std::max(1, static_cast<int>(std::lround(a_image.width * scale)));
			const int height = std::max(1, static_cast<int>(std::lround(a_image.height * scale)));
			const auto pixels = Scale(a_image, width, height);

			BITMAPINFO info{};
			info.bmiHeader.biSize = sizeof(info.bmiHeader);
			info.bmiHeader.biWidth = width;
			info.bmiHeader.biHeight = -height;  // rows from the top
			info.bmiHeader.biPlanes = 1;
			info.bmiHeader.biBitCount = 32;
			info.bmiHeader.biCompression = BI_RGB;
			void* bits = nullptr;
			const HBITMAP color = CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
			// The image's alpha decides what shows; the mask must exist all the same. Its rows are 16-bit aligned.
			const std::vector<std::uint8_t> maskBits(static_cast<std::size_t>((width + 15) / 16 * 2) * height);
			const HBITMAP mask = CreateBitmap(width, height, 1, 1, maskBits.data());
			HCURSOR cursor = nullptr;
			if (color && mask) {
				std::memcpy(bits, pixels.data(), pixels.size());
				ICONINFO icon{};
				icon.fIcon = FALSE;
				icon.xHotspot = static_cast<DWORD>(std::clamp(static_cast<int>(std::lround(a_image.hotspot.x * scale)), 0, width - 1));
				icon.yHotspot = static_cast<DWORD>(std::clamp(static_cast<int>(std::lround(a_image.hotspot.y * scale)), 0, height - 1));
				icon.hbmMask = mask;
				icon.hbmColor = color;
				cursor = CreateIconIndirect(&icon);
			}
			if (!cursor)
				logger::warn("[Menu] a {}x{} cursor image could not be made into a Windows cursor (error {})", width, height, GetLastError());
			if (color)
				DeleteObject(color);
			if (mask)
				DeleteObject(mask);
			return cursor;
		}

		HCURSOR SystemCursor(int a_cursor)
		{
			LPCWSTR name = MAKEINTRESOURCEW(32512);  // IDC_ARROW
			switch (a_cursor) {
			case ImGuiMouseCursor_TextInput:
				name = MAKEINTRESOURCEW(32513);  // IDC_IBEAM
				break;
			case ImGuiMouseCursor_ResizeAll:
				name = MAKEINTRESOURCEW(32646);  // IDC_SIZEALL
				break;
			case ImGuiMouseCursor_ResizeNS:
				name = MAKEINTRESOURCEW(32645);  // IDC_SIZENS
				break;
			case ImGuiMouseCursor_ResizeEW:
				name = MAKEINTRESOURCEW(32644);  // IDC_SIZEWE
				break;
			case ImGuiMouseCursor_ResizeNESW:
				name = MAKEINTRESOURCEW(32643);  // IDC_SIZENESW
				break;
			case ImGuiMouseCursor_ResizeNWSE:
				name = MAKEINTRESOURCEW(32642);  // IDC_SIZENWSE
				break;
			case ImGuiMouseCursor_Hand:
				name = MAKEINTRESOURCEW(32649);  // IDC_HAND
				break;
			case ImGuiMouseCursor_Wait:
				name = MAKEINTRESOURCEW(32514);  // IDC_WAIT
				break;
			case ImGuiMouseCursor_Progress:
				name = MAKEINTRESOURCEW(32650);  // IDC_APPSTARTING
				break;
			case ImGuiMouseCursor_NotAllowed:
				name = MAKEINTRESOURCEW(32648);  // IDC_NO
				break;
			default:
				break;
			}
			return LoadCursorW(nullptr, name);
		}

		void Want(int a_cursor)
		{
			const int before = GetShared().wanted.exchange(a_cursor, std::memory_order_acq_rel);
			if (before == a_cursor)
				return;
			// WM_SETCURSOR comes only when the mouse moves.
			if (const auto window = GetFrame().window)
				PostMessageW(window, ApplyMessage(), 0, 0);
		}

		bool OverClient(HWND a_window)
		{
			POINT point{};
			RECT client{};
			if (!GetCursorPos(&point) || WindowFromPoint(point) != a_window || !ScreenToClient(a_window, &point))
				return false;
			return GetClientRect(a_window, &client) && PtInRect(&client, point);
		}

		/** @brief Confines the cursor to the game's window while a_confine, and puts the previous confinement back after. Window thread. */
		void Confine(Window& a_state, bool a_confine)
		{
			const HWND window = GetShared().window.load(std::memory_order_acquire);
			RECT rect{};
			if (a_confine && window && GetForegroundWindow() == window && !IsIconic(window) && GetClientRect(window, &rect)) {
				MapWindowPoints(window, nullptr, reinterpret_cast<POINT*>(&rect), 2);
				RECT current{};
				if (rect.right <= rect.left || rect.bottom <= rect.top || !GetClipCursor(&current))
					return;
				if (a_state.confined && EqualRect(&current, &a_state.clip) && EqualRect(&a_state.clip, &rect))
					return;
				if (!a_state.confined)
					a_state.clipBefore = current;
				if (ClipCursor(&rect))
					a_state.confined = GetClipCursor(&a_state.clip);
				return;
			}
			if (!std::exchange(a_state.confined, false))
				return;
			// Windows drops the clip on a focus change, and another program may have set its own since.
			RECT current{};
			if (GetClipCursor(&current) && EqualRect(&current, &a_state.clip))
				ClipCursor(window && GetForegroundWindow() == window ? &a_state.clipBefore : nullptr);
		}

		/** @brief Brings the window thread's cursor to what the frame wants. a_overClient: the cursor is the game's to set. */
		void Apply(bool a_overClient)
		{
			static Window s_window;
			auto& window = s_window;
			auto& shared = GetShared();
			std::optional<Handles> rebuilt;
			{
				std::scoped_lock lock(shared.mutex);
				rebuilt.swap(shared.rebuilt);
			}
			if (rebuilt)
				std::swap(window.handles, *rebuilt);

			const int wanted = shared.wanted.load(std::memory_order_acquire);
			if (wanted != kOff) {
				if (!std::exchange(window.showing, true))
					window.gameCursor = GetCursor();
				// The game hides its cursor through the display count, and may lower it again (a focus change), so it is checked each time.
				constexpr int kMaxRaises = 32;
				while (window.raised < kMaxRaises) {
					const int count = ShowCursor(TRUE);
					if (count > 0) {  // it was already visible
						ShowCursor(FALSE);
						break;
					}
					++window.raised;
					if (count == 0)
						break;
				}
				if (a_overClient) {
					HCURSOR cursor = nullptr;
					if (wanted >= 0 && wanted < ImGuiMouseCursor_COUNT)
						cursor = window.handles[static_cast<std::size_t>(wanted)] ? window.handles[static_cast<std::size_t>(wanted)] : SystemCursor(wanted);
					SetCursor(cursor);
				}
				static std::once_flag s_logged;
				std::call_once(s_logged, [&] {
					const auto images = std::ranges::count_if(window.handles, [](HCURSOR a_handle) { return a_handle != nullptr; });
					logger::info("[Menu] hardware cursor: the game's display count was raised {} time(s), its cursor was {}; {} theme image(s)", window.raised,
						window.gameCursor ? "set" : "none", images);
				});
			} else if (std::exchange(window.showing, false)) {
				for (; window.raised > 0; --window.raised)
					ShowCursor(FALSE);
				if (a_overClient)
					SetCursor(window.gameCursor);
			}

			Confine(window, wanted != kOff && !shared.backgroundMouse.load(std::memory_order_acquire));

			// After SetCursor: a cursor in use must not be destroyed.
			if (rebuilt)
				DestroyAll(*rebuilt);
		}
	}

	void SetImages(Images a_images)
	{
		auto& frame = GetFrame();
		frame.images = std::move(a_images);
		frame.dirty = true;
	}

	bool Publish(HWND a_window, ImGuiMouseCursor a_cursor, float a_scale)
	{
		if (!a_window)
			return false;
		auto& frame = GetFrame();
		auto& shared = GetShared();
		frame.window = a_window;
		shared.window.store(a_window, std::memory_order_release);

		if (frame.dirty || frame.scale != a_scale) {
			Handles handles{};
			for (std::size_t i = 0; i < handles.size(); ++i)
				if (!frame.images[i].pixels.empty())
					handles[i] = Build(frame.images[i], a_scale);
			std::optional<Handles> untaken(handles);
			{
				std::scoped_lock lock(shared.mutex);
				untaken.swap(shared.rebuilt);
			}
			if (untaken)
				DestroyAll(*untaken);
			frame.dirty = false;
			frame.scale = a_scale;
			PostMessageW(a_window, ApplyMessage(), 0, 0);
		}
		Want(std::clamp<int>(a_cursor, ImGuiMouseCursor_None, ImGuiMouseCursor_COUNT - 1));

		// The window thread needs a moment to apply a new cursor, so only a cursor that stays hidden counts.
		constexpr auto kGrace = std::chrono::milliseconds(250);
		CURSORINFO info{ sizeof(CURSORINFO) };
		const bool hidden = GetForegroundWindow() == a_window && GetCursorInfo(&info) && !(info.flags & CURSOR_SHOWING);
		if (!hidden) {
			frame.hiddenSince.reset();
			frame.drawn = false;
			return true;
		}
		const auto now = std::chrono::steady_clock::now();
		if (!frame.hiddenSince)
			frame.hiddenSince = now;
		if (!frame.drawn && now - *frame.hiddenSince >= kGrace) {
			frame.drawn = true;
			static std::once_flag s_logged;
			std::call_once(s_logged, [] { logger::info("[Menu] Windows keeps the hardware cursor hidden; the menu draws its cursor until it shows"); });
		}
		return !frame.drawn;
	}

	void Hide()
	{
		auto& frame = GetFrame();
		frame.hiddenSince.reset();
		frame.drawn = false;
		Want(kOff);
	}

	void ServeMouse(RE::BSWin32MouseDevice* a_mouse)
	{
		auto& shared = GetShared();
		const HWND window = shared.window.load(std::memory_order_acquire);
		if (!a_mouse || !window)
			return;
		const bool background = a_mouse->BSMouseDevice::GetRuntimeData().backgroundMouse;
		shared.backgroundMouse.store(background, std::memory_order_release);

		const bool share = !background && shared.wanted.load(std::memory_order_acquire) != kOff;
		if (share == shared.mouseShared.load(std::memory_order_acquire))
			return;
		auto* device = reinterpret_cast<IDirectInputDevice8A*>(a_mouse->GetRuntimeData().dInputDevice);
		if (!device)
			return;
		// The level can only change while the device is not acquired.
		device->Unacquire();
		const HRESULT result = device->SetCooperativeLevel(window, DISCL_FOREGROUND | (share ? DISCL_NONEXCLUSIVE : DISCL_EXCLUSIVE));
		// Fails while the window is unfocused; the engine's next read acquires it then.
		device->Acquire();
		// Recorded on failure too: the device keeps its mode, and asking again every poll would only drop input.
		shared.mouseShared.store(share, std::memory_order_release);
		if (FAILED(result)) {
			static std::once_flag s_logged;
			std::call_once(s_logged, [&] { logger::warn("[Menu] the game's mouse device could not be made {} (error 0x{:08X})", share ? "shared" : "exclusive", static_cast<std::uint32_t>(result)); });
		}
	}

	void OnMouseOpened()
	{
		GetShared().mouseShared.store(false, std::memory_order_release);
	}

	bool HandleMessage(HWND a_window, UINT a_message, WPARAM a_wParam, LPARAM a_lParam)
	{
		if (a_message == ApplyMessage()) {
			Apply(OverClient(a_window));
			return true;
		}
		const bool wanted = GetShared().wanted.load(std::memory_order_acquire) != kOff;
		if (!wanted)
			return false;
		if (a_message == WM_SETCURSOR && reinterpret_cast<HWND>(a_wParam) == a_window && LOWORD(a_lParam) == HTCLIENT) {
			Apply(true);
			return true;
		}
		// The engine may change its cursor on a focus change; the posted message runs after its handler. The confinement follows the window.
		if (a_message == WM_SETFOCUS || a_message == WM_KILLFOCUS || a_message == WM_ACTIVATEAPP || a_message == WM_WINDOWPOSCHANGED)
			PostMessageW(a_window, ApplyMessage(), 0, 0);
		return false;
	}
}
