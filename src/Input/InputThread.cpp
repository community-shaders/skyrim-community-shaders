#include "PCH.h"

#include "Input/InputThread.h"

#include "Input/Seqlock.h"

#ifndef DIRECTINPUT_VERSION
#	define DIRECTINPUT_VERSION 0x0800
#endif
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <deque>
#include <dinput.h>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace Input::Thread
{
	namespace
	{
		// The mouse in Raw Input's terms: HID's generic desktop page, mouse usage.
		constexpr USHORT kMouseUsagePage = 0x01, kMouseUsage = 0x02;

		// This many losses of the registration within the window give up on Raw Input: another registrant keeps taking the mouse.
		constexpr std::size_t kMaxLosses = 3;
		constexpr double kLossWindowSeconds = 60.0;

		struct State
		{
			Seqlock<Sample> published;
			std::atomic<bool> running{ false };
			std::atomic<Source> source{ Source::None };
			std::atomic<IDirectInputDevice8A*> newDevice{ nullptr };  // the game's new mouse and a reference to it, until the thread takes both
			std::atomic<IDirectInputDevice8A*> oldDevice{ nullptr };  // the mouse the thread had before and its reference, for the poll to release
			IDirectInputDevice8A* givenDevice = nullptr;              // the last mouse the game's poll gave. Game poll only
			bool acquired = false;                                    // the poll acquired it. Game poll only
			std::atomic<HWND> gameWindow{ nullptr };
			std::atomic<bool> clipAllowed{ false };
			std::atomic<bool> menuCursor{ false };  // CS's menu shows the Windows cursor
			std::atomic<bool> clipped{ false };
			HANDLE wake = nullptr;
			std::atomic<Source> wanted{ Source::None };   // the setting; None until the game's first poll gives it
			std::atomic<Source> applied{ Source::None };  // the setting the thread last applied
		};

		State& Get()
		{
			static State state;
			return state;
		}

		std::int64_t Now()
		{
			LARGE_INTEGER counter;
			QueryPerformanceCounter(&counter);
			return counter.QuadPart;
		}

		double Frequency()
		{
			static const double frequency = [] {
				LARGE_INTEGER value;
				QueryPerformanceFrequency(&value);
				return static_cast<double>(value.QuadPart);
			}();
			return frequency;
		}

		std::vector<RAWINPUTDEVICE> Registrations()
		{
			UINT count = 0;
			GetRegisteredRawInputDevices(nullptr, &count, sizeof(RAWINPUTDEVICE));
			std::vector<RAWINPUTDEVICE> list(count);
			if (count && GetRegisteredRawInputDevices(list.data(), &count, sizeof(RAWINPUTDEVICE)) == static_cast<UINT>(-1))
				list.clear();
			list.resize(std::min<std::size_t>(list.size(), count));
			return list;
		}

		std::string ClassOf(HWND a_window)
		{
			char name[128] = "";
			if (a_window)
				GetClassNameA(a_window, name, sizeof(name));
			return name;
		}

		/** @brief The thread's own state. The input thread only. */
		struct Worker
		{
			HWND window = nullptr;
			HANDLE timer = nullptr;
			Sample sample;
			// Absolute-mode mice: the last position in pixels, and the fractions not yet given as counts.
			bool haveAbsolute = false;
			double absoluteX = 0.0, absoluteY = 0.0, carryX = 0.0, carryY = 0.0;
			std::int64_t lastCheck = 0, lastClipCheck = 0;
			std::deque<std::int64_t> losses;
			bool loggedFallback = false;
			std::vector<std::string> loggedTakers;
			IDirectInputDevice8A* device = nullptr;  // the game's DirectInput mouse, with the thread's own reference
		};

		void SetSource(Worker& a_worker, Source a_source)
		{
			Get().source.store(a_source, std::memory_order_release);
			a_worker.sample.source = a_source;
		}

		void Fallback(Worker& a_worker, const std::string& a_why)
		{
			SetSource(a_worker, Source::DirectInput);
			if (!std::exchange(a_worker.loggedFallback, true))
				logger::warn("[Input] the mouse falls back to DirectInput read at 1 kHz: {}", a_why);
		}

		/** @brief The window that gets the process's Raw Input mouse, null for the focused one. Empty when none is registered. */
		std::optional<HWND> MouseTarget()
		{
			for (const auto& device : Registrations())
				if (device.usUsagePage == kMouseUsagePage && device.usUsage == kMouseUsage)
					return device.hwndTarget;
			return std::nullopt;
		}

		/** @brief The mouse buttons physically down now, as a Sample holds them. */
		std::uint8_t HeldButtons()
		{
			constexpr std::array<int, kButtonCount> kKeys{ VK_LBUTTON, VK_RBUTTON, VK_MBUTTON, VK_XBUTTON1, VK_XBUTTON2 };
			std::uint8_t held = 0;
			for (std::size_t i = 0; i < kKeys.size(); ++i)
				if (GetAsyncKeyState(kKeys[i]) & 0x8000)
					held |= static_cast<std::uint8_t>(1u << i);
			return held;
		}

		bool Register(Worker& a_worker)
		{
			const RAWINPUTDEVICE device{ kMouseUsagePage, kMouseUsage, RIDEV_INPUTSINK, a_worker.window };
			if (!RegisterRawInputDevices(&device, 1, sizeof(device)))
				return false;
			// Raw Input reports only changes, so a button released before the registration would stay down. Changes from here on are queued.
			a_worker.sample.buttons = HeldButtons();
			return true;
		}

		/** @brief Gives up the thread's registration, unless another registrant has taken the mouse since. */
		void Unregister(const Worker& a_worker)
		{
			if (MouseTarget() != a_worker.window)
				return;
			const RAWINPUTDEVICE device{ kMouseUsagePage, kMouseUsage, RIDEV_REMOVE, nullptr };
			RegisterRawInputDevices(&device, 1, sizeof(device));
		}

		void OnMouse(Worker& a_worker, const RAWMOUSE& a_mouse)
		{
			auto& sample = a_worker.sample;
			std::int32_t dx = 0, dy = 0;
			if (a_mouse.usFlags & MOUSE_MOVE_ABSOLUTE) {
				// Tablets and remote sessions report positions (0 to 65535 across the screen): the difference to the last one is the motion.
				const bool desktop = (a_mouse.usFlags & MOUSE_VIRTUAL_DESKTOP) != 0;
				const double width = GetSystemMetrics(desktop ? SM_CXVIRTUALSCREEN : SM_CXSCREEN);
				const double height = GetSystemMetrics(desktop ? SM_CYVIRTUALSCREEN : SM_CYSCREEN);
				const double x = a_mouse.lLastX / 65535.0 * width, y = a_mouse.lLastY / 65535.0 * height;
				if (a_worker.haveAbsolute) {
					a_worker.carryX += x - a_worker.absoluteX;
					a_worker.carryY += y - a_worker.absoluteY;
					dx = static_cast<std::int32_t>(a_worker.carryX);
					dy = static_cast<std::int32_t>(a_worker.carryY);
					a_worker.carryX -= dx;
					a_worker.carryY -= dy;
				}
				a_worker.absoluteX = x;
				a_worker.absoluteY = y;
				a_worker.haveAbsolute = true;
			} else {
				dx = a_mouse.lLastX;
				dy = a_mouse.lLastY;
				a_worker.haveAbsolute = false;
			}
			const auto flags = a_mouse.usButtonFlags;
			constexpr std::array<std::pair<USHORT, USHORT>, kButtonCount> kButtons{ { { RI_MOUSE_BUTTON_1_DOWN, RI_MOUSE_BUTTON_1_UP }, { RI_MOUSE_BUTTON_2_DOWN, RI_MOUSE_BUTTON_2_UP },
				{ RI_MOUSE_BUTTON_3_DOWN, RI_MOUSE_BUTTON_3_UP }, { RI_MOUSE_BUTTON_4_DOWN, RI_MOUSE_BUTTON_4_UP }, { RI_MOUSE_BUTTON_5_DOWN, RI_MOUSE_BUTTON_5_UP } } };
			for (std::size_t i = 0; i < kButtons.size(); ++i) {
				if (flags & kButtons[i].first)
					sample.buttons |= static_cast<std::uint8_t>(1u << i);
				if (flags & kButtons[i].second)
					sample.buttons &= static_cast<std::uint8_t>(~(1u << i));
			}
			if (!sample.foreground)
				return;
			sample.x += dx;
			sample.y += dy;
			if (flags & RI_MOUSE_WHEEL)
				sample.wheel += static_cast<SHORT>(a_mouse.usButtonData);
		}

		void ReadMessages(Worker& a_worker)
		{
			MSG message;
			alignas(8) std::array<std::byte, 256> buffer;
			while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
				if (message.message == WM_INPUT && a_worker.sample.source == Source::RawInput) {
					UINT size = static_cast<UINT>(buffer.size());
					if (GetRawInputData(reinterpret_cast<HRAWINPUT>(message.lParam), RID_INPUT, buffer.data(), &size, sizeof(RAWINPUTHEADER)) != static_cast<UINT>(-1)) {
						const auto* input = reinterpret_cast<const RAWINPUT*>(buffer.data());
						if (input->header.dwType == RIM_TYPEMOUSE)
							OnMouse(a_worker, input->data.mouse);
					}
				}
				DispatchMessageW(&message);
			}
		}

		/** @brief Takes the mouse the game's poll gave, if it is a new one, and hands back the one before it. */
		void TakeDevice(Worker& a_worker)
		{
			auto& state = Get();
			// The poll has not released the last old one yet.
			if (state.oldDevice.load(std::memory_order_acquire))
				return;
			auto* device = state.newDevice.exchange(nullptr, std::memory_order_acq_rel);
			if (!device)
				return;
			state.oldDevice.store(std::exchange(a_worker.device, device), std::memory_order_release);
		}

		void ReadFallback(Worker& a_worker)
		{
			auto* device = a_worker.device;
			auto& sample = a_worker.sample;
			if (!device || !sample.foreground) {
				sample.buttons = 0;
				return;
			}
			DIMOUSESTATE2 read{};
			device->Poll();
			// Fails while the device is not acquired: after a focus change, until the game's next poll.
			if (FAILED(device->GetDeviceState(sizeof(read), &read))) {
				sample.buttons = 0;
				return;
			}
			sample.x += read.lX;
			sample.y += read.lY;
			sample.wheel += read.lZ;
			sample.buttons = 0;
			for (std::size_t i = 0; i < kButtonCount; ++i)
				if (read.rgbButtons[i] & 0x80)
					sample.buttons |= static_cast<std::uint8_t>(1u << i);
		}

		/** @brief Once a second: the mouse's Raw Input target is still this thread's window. Retakes it, or falls back after repeated losses. */
		void CheckRegistration(Worker& a_worker, std::int64_t a_now)
		{
			const auto target = MouseTarget();
			if (target == a_worker.window)
				return;
			const auto taker = target ? ClassOf(*target) : std::string("none");
			if (std::ranges::find(a_worker.loggedTakers, taker) == a_worker.loggedTakers.end()) {
				a_worker.loggedTakers.push_back(taker);
				logger::info("[Input] the mouse's Raw Input registration was {} (window class '{}'); taking it back", target ? "taken" : "removed", taker);
			}
			a_worker.losses.push_back(a_now);
			while (!a_worker.losses.empty() && a_now - a_worker.losses.front() > static_cast<std::int64_t>(kLossWindowSeconds * Frequency()))
				a_worker.losses.pop_front();
			if (a_worker.losses.size() >= kMaxLosses) {
				Fallback(a_worker, "the Raw Input registration keeps being taken (another mod reads the mouse with Raw Input or DirectInput)");
				return;
			}
			if (!Register(a_worker))
				Fallback(a_worker, fmt::format("RegisterRawInputDevices failed again (error {})", GetLastError()));
		}

		/** @brief The setting asks for DirectInput: the thread gives up its Raw Input registration, so DirectInput's Acquire can register. */
		void UseDirectInput(Worker& a_worker)
		{
			if (a_worker.sample.source == Source::RawInput)
				Unregister(a_worker);
			SetSource(a_worker, Source::DirectInput);
			logger::info("[Input] the mouse is read with DirectInput at 1 kHz (Use Hardware Cursor is off)");
		}

		/**
		 * @brief The setting asks for Raw Input: the thread registers, or falls back when that fails. The game's poll has unacquired the
		 * DirectInput mouse, which removed the mouse's registration.
		 */
		void UseRawInput(Worker& a_worker, std::int64_t a_now)
		{
			a_worker.losses.clear();
			a_worker.loggedFallback = false;
			a_worker.lastCheck = a_now;
			if (!a_worker.window) {
				Fallback(a_worker, "the input thread has no window");
				return;
			}
			if (!Register(a_worker)) {
				Fallback(a_worker, fmt::format("RegisterRawInputDevices failed (error {})", GetLastError()));
				return;
			}
			SetSource(a_worker, Source::RawInput);
			logger::info("[Input] the mouse is read with Raw Input");
		}

		void ReleaseClip()
		{
			auto& state = Get();
			if (state.clipped.exchange(false, std::memory_order_acq_rel))
				ClipCursor(nullptr);
		}

		/** @brief Confines the cursor to the game's window while the window has the foreground, the game allows it, and the cursor is hidden or the menu's. Releases it otherwise. */
		void UpdateClip(HWND a_foreground)
		{
			auto& state = Get();
			const HWND game = state.gameWindow.load(std::memory_order_acquire);
			CURSORINFO cursor{ sizeof(CURSORINFO) };
			const bool hidden = GetCursorInfo(&cursor) && !(cursor.flags & CURSOR_SHOWING);
			const bool confinable = hidden || state.menuCursor.load(std::memory_order_acquire);
			RECT rect{};
			bool want = game && a_foreground == game && confinable && state.clipAllowed.load(std::memory_order_acquire) && !IsIconic(game) && GetClientRect(game, &rect);
			if (want) {
				POINT topLeft{ rect.left, rect.top }, bottomRight{ rect.right, rect.bottom };
				want = ClientToScreen(game, &topLeft) && ClientToScreen(game, &bottomRight);
				rect = { topLeft.x, topLeft.y, bottomRight.x, bottomRight.y };
				want = want && rect.right > rect.left && rect.bottom > rect.top;
			}
			if (!want) {
				ReleaseClip();
				return;
			}
			RECT current{};
			GetClipCursor(&current);
			if (state.clipped.load(std::memory_order_acquire) && EqualRect(&current, &rect))
				return;
			if (ClipCursor(&rect))
				state.clipped.store(true, std::memory_order_release);
		}

		void Step(Worker& a_worker)
		{
			auto& state = Get();
			auto& sample = a_worker.sample;
			const auto now = Now();
			const double frequency = Frequency();

			const HWND foreground = GetForegroundWindow();
			DWORD process = 0;
			if (foreground)
				GetWindowThreadProcessId(foreground, &process);
			const bool wasForeground = sample.foreground;
			sample.foreground = process == GetCurrentProcessId();
			if (!sample.foreground && wasForeground) {
				a_worker.haveAbsolute = false;
				sample.buttons = 0;
			}

			ReadMessages(a_worker);

			TakeDevice(a_worker);
			if (const auto wanted = state.wanted.load(std::memory_order_acquire); wanted != state.applied.load(std::memory_order_relaxed)) {
				if (wanted == Source::RawInput)
					UseRawInput(a_worker, now);
				else
					UseDirectInput(a_worker);
				state.applied.store(wanted, std::memory_order_release);
			}
			if (sample.source == Source::DirectInput)
				ReadFallback(a_worker);
			else if (sample.source == Source::RawInput && now - a_worker.lastCheck >= static_cast<std::int64_t>(frequency)) {
				a_worker.lastCheck = now;
				CheckRegistration(a_worker, now);
			}

			if (!sample.foreground)
				ReleaseClip();
			else if (now - a_worker.lastClipCheck >= static_cast<std::int64_t>(frequency / 200.0)) {
				a_worker.lastClipCheck = now;
				UpdateClip(foreground);
			}

			state.published.Store(sample);
		}

		DWORD WINAPI Run(void*)
		{
			SetThreadDescription(GetCurrentThread(), L"CS input");
			SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
			auto& state = Get();
			Worker worker;

			const auto instance = GetModuleHandleW(nullptr);
			WNDCLASSEXW windowClass{ sizeof(WNDCLASSEXW) };
			windowClass.lpfnWndProc = DefWindowProcW;
			windowClass.hInstance = instance;
			windowClass.lpszClassName = L"CommunityShadersInput";
			RegisterClassExW(&windowClass);
			worker.window = CreateWindowExW(0, windowClass.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, instance, nullptr);

			if (!worker.window)
				logger::warn("[Input] the input thread's window could not be created (error {})", GetLastError());

			// Another mod's registration here explains a later loss or fallback.
			for (const auto& device : Registrations())
				logger::info("[Input] Raw Input before the input thread: page {} usage {} flags {:#x} window class '{}'", device.usUsagePage, device.usUsage,
					device.dwFlags, ClassOf(device.hwndTarget));

			// A high-resolution timer paces the 1 ms DirectInput reads; mouse reports wake the thread at once.
			worker.timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
			if (!worker.timer)
				worker.timer = CreateWaitableTimerW(nullptr, FALSE, nullptr);
			state.published.Store(worker.sample);
			state.running.store(true, std::memory_order_release);

			for (;;) {
				const bool fast = worker.sample.source == Source::DirectInput;
				const HANDLE handles[2]{ state.wake, worker.timer };
				DWORD count = 1;
				if (fast && worker.timer) {
					LARGE_INTEGER due;
					due.QuadPart = -10000;  // 1 ms, relative, in 100 ns units
					SetWaitableTimer(worker.timer, &due, 0, nullptr, nullptr, FALSE);
					count = 2;
				}
				MsgWaitForMultipleObjectsEx(count, handles, fast ? 2 : 10, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
				Step(worker);
			}
		}
	}

	bool Start()
	{
		auto& state = Get();
		state.wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
		const HANDLE thread = state.wake ? CreateThread(nullptr, 0, &Run, nullptr, 0, nullptr) : nullptr;
		if (!thread) {
			logger::warn("[Input] the input thread could not be started (error {})", GetLastError());
			return false;
		}
		CloseHandle(thread);
		std::atexit(&ReleaseClip);
		return true;
	}

	bool Running()
	{
		return Get().running.load(std::memory_order_acquire);
	}

	Sample Read()
	{
		return Get().published.Load();
	}

	void SetRawInput(bool a_rawInput)
	{
		auto& state = Get();
		const auto wanted = a_rawInput ? Source::RawInput : Source::DirectInput;
		if (state.wanted.load(std::memory_order_relaxed) == wanted)
			return;
		// Unacquire removes the mouse's Raw Input registration, so it goes before the thread registers.
		if (a_rawInput && std::exchange(state.acquired, false))
			state.givenDevice->Unacquire();
		state.wanted.store(wanted, std::memory_order_release);
		if (state.wake)
			SetEvent(state.wake);
	}

	void ServeMouseDevice(IDirectInputDevice8A* a_device)
	{
		auto& state = Get();
		if (auto* old = state.oldDevice.exchange(nullptr, std::memory_order_acq_rel))
			old->Release();
		if (!a_device)
			return;
		// The last one given is still referenced here or by the thread, so a new device cannot have its address.
		if (a_device != state.givenDevice) {
			a_device->AddRef();
			state.givenDevice = a_device;
			state.acquired = false;
			if (auto* unused = state.newDevice.exchange(a_device, std::memory_order_acq_rel))
				unused->Release();  // the thread never took it
		}
		// Not while the thread is still switching: it removes or makes its Raw Input registration then.
		const bool switching = state.applied.load(std::memory_order_acquire) != state.wanted.load(std::memory_order_relaxed);
		if (!switching && state.source.load(std::memory_order_acquire) == Source::DirectInput)
			state.acquired = SUCCEEDED(a_device->Acquire());  // S_FALSE: it already was
	}

	void SetGameState(HWND a_window, bool a_clipAllowed)
	{
		auto& state = Get();
		state.gameWindow.store(a_window, std::memory_order_release);
		state.clipAllowed.store(a_clipAllowed, std::memory_order_release);
	}

	void SetMenuCursor(bool a_shown)
	{
		Get().menuCursor.store(a_shown, std::memory_order_release);
	}
}
