#include "PCH.h"

#include "Menu/HardwareCursor.h"

#include "Input/CursorGate.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <memory>
#include <mutex>
#include <optional>

#include <DirectXTex.h>

namespace HardwareCursor
{
	namespace
	{
		using Handles = std::array<HCURSOR, ImGuiMouseCursor_COUNT>;

		constexpr int kOff = ImGuiMouseCursor_None - 1;  // no cursor at all, unlike ImGuiMouseCursor_None, which is a hidden one

		struct Theme
		{
			std::shared_ptr<const Images> images;
			float scale = 0.0f;
		};

		struct Shared
		{
			std::atomic<int> wanted{ kOff };
			std::mutex mutex;            // guards theme, never held while a cursor is made or the system is called
			std::optional<Theme> theme;  // the newest one the window thread has not taken
		};

		// The ImGui frame's side.
		struct Frame
		{
			std::shared_ptr<const Images> images = std::make_shared<const Images>();
			bool dirty = false;
			float scale = 0.0f;
			HWND window = nullptr;
			std::optional<std::chrono::steady_clock::time_point> hiddenSince;
			bool drawn = false;  // Windows keeps it hidden, so the caller draws it
		};

		// The window thread's side.
		struct Window
		{
			Handles handles{};
			bool showing = false;
			HCURSOR gameCursor = nullptr;
			int raised = 0;  // ShowCursor(TRUE) calls to undo
		};

		Shared g_shared;
		Frame g_frame;

		UINT ApplyMessage()
		{
			static const UINT message = RegisterWindowMessageW(L"CommunityShaders.ApplyCursor");
			return message;
		}

		/**
		* @brief As BGRA with straight alpha. Resized premultiplied, so clear pixels leave no fringe. Without WIC, which needs COM on the
		* calling thread.
		*/
		bool Scale(const Image& a_image, int a_width, int a_height, DirectX::ScratchImage& a_out)
		{
			const std::size_t row = static_cast<std::size_t>(a_image.width) * 4;
			const DirectX::Image source{ static_cast<std::size_t>(a_image.width), static_cast<std::size_t>(a_image.height), DXGI_FORMAT_R8G8B8A8_UNORM, row,
				row * a_image.height, const_cast<std::uint8_t*>(a_image.pixels.data()) };
			DirectX::ScratchImage premultiplied, resized, straight;
			return SUCCEEDED(DirectX::PremultiplyAlpha(source, DirectX::TEX_PMALPHA_DEFAULT, premultiplied)) &&
			       SUCCEEDED(DirectX::Resize(*premultiplied.GetImage(0, 0, 0), a_width, a_height, DirectX::TEX_FILTER_TRIANGLE | DirectX::TEX_FILTER_FORCE_NON_WIC, resized)) &&
			       SUCCEEDED(DirectX::PremultiplyAlpha(*resized.GetImage(0, 0, 0), DirectX::TEX_PMALPHA_REVERSE, straight)) &&
			       SUCCEEDED(DirectX::Convert(*straight.GetImage(0, 0, 0), DXGI_FORMAT_B8G8R8A8_UNORM, DirectX::TEX_FILTER_FORCE_NON_WIC, DirectX::TEX_THRESHOLD_DEFAULT, a_out));
		}

		HCURSOR Build(const Image& a_image, float a_scale)
		{
			constexpr int kMaxSize = 256;
			if (a_image.width <= 0 || a_image.height <= 0 || a_image.pixels.size() != static_cast<std::size_t>(a_image.width) * a_image.height * 4)
				return nullptr;
			const float scale = std::min(a_scale, static_cast<float>(kMaxSize) / std::max(a_image.width, a_image.height));
			const int width = std::max(1, static_cast<int>(std::lround(a_image.width * scale)));
			const int height = std::max(1, static_cast<int>(std::lround(a_image.height * scale)));
			DirectX::ScratchImage scaled;
			const bool resized = Scale(a_image, width, height, scaled);

			BITMAPINFO info{};
			info.bmiHeader.biSize = sizeof(info.bmiHeader);
			info.bmiHeader.biWidth = width;
			info.bmiHeader.biHeight = -height;  // rows from the top
			info.bmiHeader.biPlanes = 1;
			info.bmiHeader.biBitCount = 32;
			info.bmiHeader.biCompression = BI_RGB;
			void* bits = nullptr;
			const HBITMAP color = CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
			// Unused with an alpha channel but required. Its rows are 16-bit aligned.
			const std::vector<std::uint8_t> maskBits(static_cast<std::size_t>((width + 15) / 16 * 2) * height);
			const HBITMAP mask = CreateBitmap(width, height, 1, 1, maskBits.data());
			HCURSOR cursor = nullptr;
			if (resized && color && mask) {
				std::memcpy(bits, scaled.GetPixels(), static_cast<std::size_t>(width) * height * 4);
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

		/** @brief Windows' cursor id for each ImGuiMouseCursor. The IDC_ names are pointers, so the ids are written as numbers. */
		constexpr std::array<WORD, ImGuiMouseCursor_COUNT> kSystemCursors = {
			32512,  // Arrow: IDC_ARROW
			32513,  // TextInput: IDC_IBEAM
			32646,  // ResizeAll: IDC_SIZEALL
			32645,  // ResizeNS: IDC_SIZENS
			32644,  // ResizeEW: IDC_SIZEWE
			32643,  // ResizeNESW: IDC_SIZENESW
			32642,  // ResizeNWSE: IDC_SIZENWSE
			32649,  // Hand: IDC_HAND
			32514,  // Wait: IDC_WAIT
			32650,  // Progress: IDC_APPSTARTING
			32648,  // NotAllowed: IDC_NO
		};
		static_assert(kSystemCursors.back() != 0);

		void Want(int a_cursor)
		{
			const int before = g_shared.wanted.exchange(a_cursor, std::memory_order_acq_rel);
			if (before == a_cursor)
				return;
			Input::CursorGate::SetMenuCursor(a_cursor != kOff);
			// WM_SETCURSOR comes only when the mouse moves.
			if (const auto window = g_frame.window)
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

		/** @brief Window thread. a_overClient: the cursor is the game's to set. */
		void Apply(bool a_overClient)
		{
			static Window window;
			std::optional<Theme> theme;
			{
				std::scoped_lock lock(g_shared.mutex);
				theme.swap(g_shared.theme);
			}
			// Built here because scaling takes long, and the frame that asks is the render thread's.
			Handles replaced{};
			if (theme) {
				replaced = std::exchange(window.handles, {});
				for (std::size_t i = 0; i < window.handles.size(); ++i)
					if (const auto& image = (*theme->images)[i]; !image.pixels.empty())
						window.handles[i] = Build(image, theme->scale);
			}

			const int wanted = g_shared.wanted.load(std::memory_order_acquire);
			if (wanted != kOff) {
				if (!std::exchange(window.showing, true))
					window.gameCursor = GetCursor();
				// The game hides its cursor through the display count and may lower it again, so it is checked each time.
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
					if (wanted >= 0 && wanted < ImGuiMouseCursor_COUNT) {
						cursor = window.handles[static_cast<std::size_t>(wanted)];
						if (!cursor)
							cursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(kSystemCursors[static_cast<std::size_t>(wanted)]));
					}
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

			// A cursor in use must not be destroyed.
			for (const auto handle : replaced)
				if (handle)
					DestroyCursor(handle);
		}
	}

	void SetImages(Images a_images)
	{
		g_frame.images = std::make_shared<const Images>(std::move(a_images));
		g_frame.dirty = true;
	}

	bool Publish(HWND a_window, ImGuiMouseCursor a_cursor, float a_scale)
	{
		if (!a_window)
			return false;
		auto& frame = g_frame;
		frame.window = a_window;

		if (frame.dirty || frame.scale != a_scale) {
			std::optional<Theme> theme(Theme{ .images = frame.images, .scale = a_scale });
			{
				std::scoped_lock lock(g_shared.mutex);
				theme.swap(g_shared.theme);
			}
			frame.dirty = false;
			frame.scale = a_scale;
			PostMessageW(a_window, ApplyMessage(), 0, 0);
		}
		Want(std::clamp<int>(a_cursor, ImGuiMouseCursor_None, ImGuiMouseCursor_COUNT - 1));

		// The window thread needs a moment to apply a new cursor.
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
		g_frame.hiddenSince.reset();
		g_frame.drawn = false;
		Want(kOff);
	}

	bool HandleMessage(HWND a_window, UINT a_message, WPARAM a_wParam, LPARAM a_lParam)
	{
		if (a_message == ApplyMessage()) {
			Apply(OverClient(a_window));
			return true;
		}
		const bool wanted = g_shared.wanted.load(std::memory_order_acquire) != kOff;
		if (!wanted)
			return false;
		if (a_message == WM_SETCURSOR && reinterpret_cast<HWND>(a_wParam) == a_window && LOWORD(a_lParam) == HTCLIENT) {
			Apply(true);
			return true;
		}
		// The engine may change its cursor on a focus change; the posted message runs after its handler.
		if (a_message == WM_SETFOCUS || a_message == WM_ACTIVATEAPP)
			PostMessageW(a_window, ApplyMessage(), 0, 0);
		return false;
	}
}
