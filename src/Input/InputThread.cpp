#include "Input/InputThread.h"

#include "Input/CursorGate.h"
#include "Input/Seqlock.h"

#include <Xinput.h>

#include <array>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <deque>
#include <vector>

namespace Input::Thread
{
	namespace
	{
		// IDirectInputDevice8's methods by vtable slot, as BSDirectInputManager calls them.
		constexpr std::size_t kAddRef = 1, kRelease = 2, kAcquire = 7, kUnacquire = 8, kGetDeviceState = 9, kPoll = 25;

		// AddRef, Release, Acquire, Unacquire and Poll: no arguments and a 32-bit result.
		unsigned long CallDevice(void* a_device, std::size_t a_slot)
		{
			return reinterpret_cast<unsigned long (*)(void*)>((*static_cast<void***>(a_device))[a_slot])(a_device);
		}

		// DIMOUSESTATE2.
		struct MouseState
		{
			std::int32_t x = 0, y = 0, z = 0;
			std::array<std::uint8_t, 8> buttons{};
		};
		static_assert(sizeof(MouseState) == 0x14);

		// Losses within this window that give up on Raw Input: another registrant keeps taking the mouse.
		constexpr std::size_t kMaxLosses = 3;
		constexpr double kLossWindowSeconds = 60.0;

		using XInputGetState_t = DWORD(WINAPI*)(DWORD, XINPUT_STATE*);

		struct State
		{
			Seqlock<Sample> published;
			std::atomic<bool> running{ false };
			std::atomic<Source> source{ Source::None };
			std::atomic<void*> newDevice{ nullptr };  // the game's new mouse and a reference to it, until the thread takes both
			std::atomic<void*> oldDevice{ nullptr };  // the mouse the thread had before and its reference, for the poll to release
			void* givenDevice = nullptr;              // the last mouse the game's poll gave. The poll only
			bool acquired = false;                    // the poll acquired it. The poll only
			std::atomic<void*> gameWindow{ nullptr };
			std::atomic<bool> clipAllowed{ false };
			std::atomic<bool> menuCursor{ false };  // CS's menu shows the Windows cursor
			std::atomic<bool> clipped{ false };
			std::atomic<std::int64_t> injectX{ 0 }, injectY{ 0 };
			std::atomic<double> rateX{ 0.0 }, rateY{ 0.0 };
			std::atomic<bool> testPad{ false };  // the test stick stands in for a gamepad
			std::atomic<double> testStickX{ 0.0 }, testStickY{ 0.0 };
			HANDLE wake = nullptr;
			std::atomic<std::uint64_t> reports{ 0 }, registrationLost{ 0 }, fallbackReads{ 0 }, padPolls{ 0 }, clips{ 0 }, clipReleases{ 0 };
			std::atomic<bool> padConnected{ false };
			std::atomic<bool> wantRaw{ true };     // the setting
			std::atomic<bool> appliedRaw{ true };  // the setting the thread last applied
			std::atomic<bool> bySetting{ false };  // DirectInput because of the setting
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
			double injectCarryX = 0.0, injectCarryY = 0.0;
			XInputGetState_t getState = nullptr;
			int pad = -1;
			std::int64_t lastPadPoll = 0, lastPadScan = 0, lastCheck = 0, lastClipCheck = 0, lastStep = 0;
			std::deque<std::int64_t> losses;
			bool loggedFallback = false;
			std::vector<std::string> loggedTakers;
			void* device = nullptr;  // the game's DirectInput mouse, with the thread's own reference
		};

		void Fallback(Worker& a_worker, const char* a_why)
		{
			Get().source.store(Source::DirectInput, std::memory_order_release);
			a_worker.sample.source = Source::DirectInput;
			if (!std::exchange(a_worker.loggedFallback, true))
				logger::warn("[Input] the mouse falls back to DirectInput read at 1 kHz: {}", a_why);
		}

		bool Register(HWND a_window)
		{
			const RAWINPUTDEVICE device{ 0x01, 0x02, RIDEV_INPUTSINK, a_window };
			return RegisterRawInputDevices(&device, 1, sizeof(device)) != FALSE;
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
			constexpr std::array<std::pair<USHORT, USHORT>, 5> kButtons{ { { RI_MOUSE_BUTTON_1_DOWN, RI_MOUSE_BUTTON_1_UP }, { RI_MOUSE_BUTTON_2_DOWN, RI_MOUSE_BUTTON_2_UP },
				{ RI_MOUSE_BUTTON_3_DOWN, RI_MOUSE_BUTTON_3_UP }, { RI_MOUSE_BUTTON_4_DOWN, RI_MOUSE_BUTTON_4_UP }, { RI_MOUSE_BUTTON_5_DOWN, RI_MOUSE_BUTTON_5_UP } } };
			for (std::size_t i = 0; i < kButtons.size(); ++i) {
				if (flags & kButtons[i].first)
					sample.buttons |= static_cast<std::uint8_t>(1u << i);
				if (flags & kButtons[i].second)
					sample.buttons &= static_cast<std::uint8_t>(~(1u << i));
			}
			Get().reports.fetch_add(1, std::memory_order_relaxed);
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

		void PollPad(Worker& a_worker, std::int64_t a_now)
		{
			auto& sample = a_worker.sample;
			if (auto& state = Get(); state.testPad.load(std::memory_order_acquire)) {
				sample.padConnected = true;
				sample.stickX = state.testStickX.load(std::memory_order_relaxed);
				sample.stickY = state.testStickY.load(std::memory_order_relaxed);
				return;
			}
			if (!a_worker.getState)
				return;
			if (a_worker.pad < 0) {
				// XInput's read of an empty slot is slow: look for a pad once a second.
				if (a_now - a_worker.lastPadScan < static_cast<std::int64_t>(Frequency()))
					return;
				a_worker.lastPadScan = a_now;
				for (int i = 0; i < XUSER_MAX_COUNT && a_worker.pad < 0; ++i) {
					XINPUT_STATE state{};
					if (a_worker.getState(i, &state) == ERROR_SUCCESS)
						a_worker.pad = i;
				}
				if (a_worker.pad < 0)
					return;
			}
			if (a_now - a_worker.lastPadPoll < static_cast<std::int64_t>(Frequency() / 1000.0))
				return;
			a_worker.lastPadPoll = a_now;
			XINPUT_STATE state{};
			Get().padPolls.fetch_add(1, std::memory_order_relaxed);
			if (a_worker.getState(a_worker.pad, &state) != ERROR_SUCCESS) {
				a_worker.pad = -1;
				sample.padConnected = false;
				sample.stickX = sample.stickY = 0.0;
				return;
			}
			sample.padConnected = true;
			sample.stickX = std::clamp(state.Gamepad.sThumbRX / 32767.0, -1.0, 1.0);
			sample.stickY = std::clamp(state.Gamepad.sThumbRY / 32767.0, -1.0, 1.0);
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
			auto& state = Get();
			auto* device = a_worker.device;
			auto& sample = a_worker.sample;
			if (!device || !sample.foreground) {
				sample.buttons = 0;
				return;
			}
			auto** vtable = *static_cast<void***>(device);
			using GetDeviceState = long (*)(void*, std::uint32_t, void*);
			MouseState read;
			CallDevice(device, kPoll);
			// Fails while the device is not acquired: after a focus change, until the game's next poll.
			if (reinterpret_cast<GetDeviceState>(vtable[kGetDeviceState])(device, sizeof(read), &read) < 0) {
				sample.buttons = 0;
				return;
			}
			state.fallbackReads.fetch_add(1, std::memory_order_relaxed);
			sample.x += read.x;
			sample.y += read.y;
			sample.wheel += read.z;
			sample.buttons = 0;
			for (std::size_t i = 0; i < 5; ++i)
				if (read.buttons[i] & 0x80)
					sample.buttons |= static_cast<std::uint8_t>(1u << i);
		}

		/** @brief Once a second: the mouse's Raw Input target is still this thread's window. Retakes it, or falls back after repeated losses. */
		void CheckRegistration(Worker& a_worker, std::int64_t a_now)
		{
			const auto list = Registrations();
			HWND target = nullptr;
			bool found = false;
			for (const auto& device : list) {
				if (device.usUsagePage == 0x01 && device.usUsage == 0x02) {
					target = device.hwndTarget;
					found = true;
				}
			}
			if (found && target == a_worker.window)
				return;
			auto& state = Get();
			state.registrationLost.fetch_add(1, std::memory_order_relaxed);
			const auto taker = found ? ClassOf(target) : std::string("none");
			if (std::find(a_worker.loggedTakers.begin(), a_worker.loggedTakers.end(), taker) == a_worker.loggedTakers.end()) {
				a_worker.loggedTakers.push_back(taker);
				logger::info("[Input] the mouse's Raw Input registration was {} (window class '{}'); taking it back", found ? "taken" : "removed", taker);
			}
			a_worker.losses.push_back(a_now);
			while (!a_worker.losses.empty() && a_now - a_worker.losses.front() > static_cast<std::int64_t>(kLossWindowSeconds * Frequency()))
				a_worker.losses.pop_front();
			if (a_worker.losses.size() >= kMaxLosses) {
				Fallback(a_worker, "the Raw Input registration keeps being taken (another mod reads the mouse with Raw Input or DirectInput)");
				return;
			}
			if (!Register(a_worker.window))
				Fallback(a_worker, fmt::format("RegisterRawInputDevices failed again (error {})", GetLastError()).c_str());
		}

		/** @brief The setting asks for DirectInput: the thread gives up its Raw Input registration, so DirectInput's Acquire can register. */
		void UseDirectInput(Worker& a_worker)
		{
			auto& state = Get();
			const RAWINPUTDEVICE device{ 0x01, 0x02, RIDEV_REMOVE, nullptr };
			if (a_worker.sample.source == Source::RawInput)
				RegisterRawInputDevices(&device, 1, sizeof(device));
			state.bySetting.store(true, std::memory_order_relaxed);
			state.source.store(Source::DirectInput, std::memory_order_release);
			a_worker.sample.source = Source::DirectInput;
			logger::info("[Input] the mouse is read with DirectInput at 1 kHz (Camera Latency Fix setting)");
		}

		/**
		* @brief The setting asks for Raw Input: the thread registers again. The game's poll has unacquired the DirectInput mouse, which
		* removed the mouse's registration. A failure falls back as at the start.
		*/
		void UseRawInput(Worker& a_worker, std::int64_t a_now)
		{
			auto& state = Get();
			state.bySetting.store(false, std::memory_order_relaxed);
			a_worker.losses.clear();
			a_worker.loggedFallback = false;
			a_worker.lastCheck = a_now;
			if (!a_worker.window || !Register(a_worker.window)) {
				Fallback(a_worker, fmt::format("RegisterRawInputDevices failed (error {})", GetLastError()).c_str());
				return;
			}
			state.source.store(Source::RawInput, std::memory_order_release);
			a_worker.sample.source = Source::RawInput;
			logger::info("[Input] the mouse is read with Raw Input (Camera Latency Fix setting)");
		}

		void ReleaseClip()
		{
			auto& state = Get();
			if (state.clipped.exchange(false, std::memory_order_acq_rel)) {
				ClipCursor(nullptr);
				state.clipReleases.fetch_add(1, std::memory_order_relaxed);
			}
		}

		/**
		 * @brief Confines the cursor, hidden or shown by CS's menu, to the game's window while it has the foreground and is not paused; releases it otherwise.
		 */
		void UpdateClip(HWND a_foreground)
		{
			auto& state = Get();
			const auto game = static_cast<HWND>(state.gameWindow.load(std::memory_order_acquire));
			CURSORINFO cursor{ sizeof(CURSORINFO) };
			const bool hidden = GetCursorInfo(&cursor) && !(cursor.flags & CURSOR_SHOWING);
			RECT rect{};
			const bool confinable = hidden || state.menuCursor.load(std::memory_order_acquire);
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
			if (ClipCursor(&rect)) {
				if (!state.clipped.exchange(true, std::memory_order_acq_rel))
					state.clips.fetch_add(1, std::memory_order_relaxed);
			}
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

			// The stick holds its value between polls: integrate the old value up to now, then read the new one.
			const double seconds = a_worker.lastStep ? static_cast<double>(now - a_worker.lastStep) / frequency : 0.0;
			a_worker.lastStep = now;
			sample.stickIntegralX += sample.stickX * seconds;
			sample.stickIntegralY += sample.stickY * seconds;
			PollPad(a_worker, now);
			state.padConnected.store(sample.padConnected, std::memory_order_relaxed);

			// Test counts: they skip the foreground gate, so a background test can move the mouse.
			sample.x += state.injectX.exchange(0, std::memory_order_acq_rel);
			sample.y += state.injectY.exchange(0, std::memory_order_acq_rel);
			const double rateX = state.rateX.load(std::memory_order_acquire), rateY = state.rateY.load(std::memory_order_acquire);
			if (rateX != 0.0 || rateY != 0.0) {
				a_worker.injectCarryX += rateX * seconds;
				a_worker.injectCarryY += rateY * seconds;
				const auto ix = static_cast<std::int64_t>(a_worker.injectCarryX), iy = static_cast<std::int64_t>(a_worker.injectCarryY);
				a_worker.injectCarryX -= static_cast<double>(ix);
				a_worker.injectCarryY -= static_cast<double>(iy);
				sample.x += ix;
				sample.y += iy;
			}

			TakeDevice(a_worker);
			if (const bool want = state.wantRaw.load(std::memory_order_acquire); want != state.appliedRaw.load(std::memory_order_relaxed)) {
				if (want)
					UseRawInput(a_worker, now);
				else
					UseDirectInput(a_worker);
				state.appliedRaw.store(want, std::memory_order_release);
			}
			if (sample.source == Source::DirectInput)
				ReadFallback(a_worker);
			else if (now - a_worker.lastCheck >= static_cast<std::int64_t>(frequency)) {
				a_worker.lastCheck = now;
				CheckRegistration(a_worker, now);
			}

			// The window thread may be busy when the focus leaves, and a clip another module set has to go too.
			CursorGate::ReleaseIfUnfocused();
			if (!sample.foreground)
				ReleaseClip();
			else if (now - a_worker.lastClipCheck >= static_cast<std::int64_t>(frequency / 200.0)) {
				a_worker.lastClipCheck = now;
				UpdateClip(foreground);
			}

			sample.time = now;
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

			// Whatever registered Raw Input before this thread (the evidence for which case a setup lands in).
			for (const auto& device : Registrations())
				logger::info("[Input] Raw Input before the input thread: page {} usage {} flags {:#x} window class '{}'", device.usUsagePage, device.usUsage,
					device.dwFlags, ClassOf(device.hwndTarget));

			worker.sample.source = Source::RawInput;
			state.source.store(Source::RawInput, std::memory_order_release);
			if (!worker.window)
				Fallback(worker, fmt::format("the message window could not be created (error {})", GetLastError()).c_str());
			else if (!Register(worker.window))
				Fallback(worker, fmt::format("RegisterRawInputDevices failed (error {})", GetLastError()).c_str());
			else
				logger::info("[Input] input thread: the mouse is read with Raw Input");
			worker.lastCheck = Now();

			for (const auto* name : { L"xinput1_4.dll", L"xinput1_3.dll", L"xinput9_1_0.dll" }) {
				if (const auto module = LoadLibraryW(name)) {
					worker.getState = reinterpret_cast<XInputGetState_t>(GetProcAddress(module, "XInputGetState"));
					if (worker.getState)
						break;
				}
			}
			if (!worker.getState)
				logger::warn("[Input] input thread: no XInput library; gamepad look is not read between polls");

			// A high-resolution timer paces the 1 ms polls; mouse reports wake the thread at once.
			worker.timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
			if (!worker.timer)
				worker.timer = CreateWaitableTimerW(nullptr, FALSE, nullptr);
			state.published.Store(worker.sample);
			state.running.store(true, std::memory_order_release);

			for (;;) {
				const bool fast = worker.sample.padConnected || worker.sample.source == Source::DirectInput || state.rateX.load(std::memory_order_relaxed) != 0.0 ||
				                  state.rateY.load(std::memory_order_relaxed) != 0.0;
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

	void Start()
	{
		auto& state = Get();
		if (state.wake)
			return;
		state.wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
		if (const auto thread = CreateThread(nullptr, 0, &Run, nullptr, 0, nullptr))
			CloseHandle(thread);
		else
			SKSE::stl::report_and_fail("Input thread: CreateThread failed");
		std::atexit(&ReleaseClip);
	}

	bool Running()
	{
		return Get().running.load(std::memory_order_acquire);
	}

	Sample Read()
	{
		return Get().published.Load();
	}

	void StickIntegralAt(const Sample& a_sample, std::int64_t a_time, double& a_x, double& a_y)
	{
		const double seconds = a_time > a_sample.time ? static_cast<double>(a_time - a_sample.time) / Frequency() : 0.0;
		a_x = a_sample.stickIntegralX + a_sample.stickX * seconds;
		a_y = a_sample.stickIntegralY + a_sample.stickY * seconds;
	}

	void SetRawInput(bool a_rawInput)
	{
		auto& state = Get();
		if (state.wantRaw.load(std::memory_order_relaxed) == a_rawInput)
			return;
		// Unacquire removes the mouse's Raw Input registration, so it goes before the thread registers.
		if (a_rawInput && std::exchange(state.acquired, false))
			CallDevice(state.givenDevice, kUnacquire);
		state.wantRaw.store(a_rawInput, std::memory_order_release);
		if (state.wake)
			SetEvent(state.wake);
	}

	void ServeMouseDevice(void* a_device)
	{
		auto& state = Get();
		if (auto* old = state.oldDevice.exchange(nullptr, std::memory_order_acq_rel))
			CallDevice(old, kRelease);
		if (!a_device)
			return;
		// The last one given is still referenced here or by the thread, so a new device cannot have its address.
		if (a_device != state.givenDevice) {
			CallDevice(a_device, kAddRef);
			state.givenDevice = a_device;
			state.acquired = false;
			// One the thread never took.
			if (auto* unused = state.newDevice.exchange(a_device, std::memory_order_acq_rel))
				CallDevice(unused, kRelease);
		}
		// Not while the thread is still switching: it removes or makes its Raw Input registration then.
		const bool switching = state.appliedRaw.load(std::memory_order_acquire) != state.wantRaw.load(std::memory_order_relaxed);
		// DI_OK (0) and S_FALSE (1, already acquired) are success, as the engine takes them.
		if (!switching && state.source.load(std::memory_order_acquire) == Source::DirectInput)
			state.acquired = CallDevice(a_device, kAcquire) <= 1;
	}

	void SetGameState(void* a_window, bool a_clipAllowed)
	{
		auto& state = Get();
		state.gameWindow.store(a_window, std::memory_order_release);
		state.clipAllowed.store(a_clipAllowed, std::memory_order_release);
	}

	void SetMenuCursor(bool a_shown)
	{
		Get().menuCursor.store(a_shown, std::memory_order_release);
	}

	void Inject(std::int32_t a_x, std::int32_t a_y)
	{
		auto& state = Get();
		state.injectX.fetch_add(a_x, std::memory_order_acq_rel);
		state.injectY.fetch_add(a_y, std::memory_order_acq_rel);
		if (state.wake)
			SetEvent(state.wake);
	}

	void SetInjectRate(double a_x, double a_y)
	{
		auto& state = Get();
		state.rateX.store(a_x, std::memory_order_release);
		state.rateY.store(a_y, std::memory_order_release);
		if (state.wake)
			SetEvent(state.wake);
	}

	void SetTestStick(double a_x, double a_y)
	{
		auto& state = Get();
		state.testStickX.store(a_x, std::memory_order_relaxed);
		state.testStickY.store(a_y, std::memory_order_relaxed);
		state.testPad.store(true, std::memory_order_release);
		if (state.wake)
			SetEvent(state.wake);
	}

	Stats GetStats()
	{
		const auto& state = Get();
		Stats stats;
		stats.source = state.source.load(std::memory_order_acquire);
		stats.reports = state.reports.load(std::memory_order_relaxed);
		stats.registrationLost = state.registrationLost.load(std::memory_order_relaxed);
		stats.fallbackReads = state.fallbackReads.load(std::memory_order_relaxed);
		stats.padPolls = state.padPolls.load(std::memory_order_relaxed);
		stats.clips = state.clips.load(std::memory_order_relaxed);
		stats.clipReleases = state.clipReleases.load(std::memory_order_relaxed);
		stats.clipped = state.clipped.load(std::memory_order_acquire);
		stats.padConnected = state.padConnected.load(std::memory_order_relaxed);
		stats.bySetting = state.bySetting.load(std::memory_order_relaxed);
		return stats;
	}
}
