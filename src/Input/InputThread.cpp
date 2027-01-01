#include "Input/InputThread.h"

#include "Input/CursorGate.h"
#include "Input/Seqlock.h"
#include "RenderGraph/Fatal.h"
#include "Utils/Clocks.h"

#include <Xinput.h>

#include <array>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <deque>
#include <utility>
#include <vector>

namespace Input::Thread
{
	namespace
	{
		// IDirectInputDevice8's methods by vtable slot, as BSDirectInputManager calls them.
		constexpr std::size_t kAddRef = 1, kRelease = 2, kAcquire = 7, kUnacquire = 8, kGetDeviceState = 9, kPoll = 25;

		// The methods without arguments and with a 32-bit result.
		unsigned long CallDevice(void* a_device, std::size_t a_slot)
		{
			return reinterpret_cast<unsigned long (*)(void*)>((*static_cast<void***>(a_device))[a_slot])(a_device);
		}

		struct MouseState
		{
			std::int32_t x = 0, y = 0, z = 0;
			std::array<std::uint8_t, 8> buttons{};
		};
		static_assert(sizeof(MouseState) == 0x14);

		// This many losses in the window give up on Raw Input: another registrant keeps taking the mouse.
		constexpr std::size_t kMaxLosses = 3;
		constexpr double kLossWindowSeconds = 60.0;

		using XInputGetState_t = DWORD(WINAPI*)(DWORD, XINPUT_STATE*);

		struct State
		{
			Seqlock<Sample> published;
			std::atomic<Source> source{ Source::None };  // for the game's poll, set before applied
			std::atomic<void*> newDevice{ nullptr };     // the game's new mouse with a reference, until the thread takes both
			std::atomic<void*> oldDevice{ nullptr };     // the thread's last mouse with its reference, for the poll to release
			void* givenDevice = nullptr;                 // the last mouse the game's poll gave. The poll's own
			bool acquired = false;                       // by the poll. The poll's own
			HANDLE wake = nullptr;
			// The source asked for, as the number of the request. Each request switches, so the odd ones ask for DirectInput.
			std::atomic<std::uint32_t> asked{ 0 };
			std::atomic<std::uint32_t> applied{ 0 };  // the request the thread has finished
		};

		State& Get()
		{
			static State state;
			return state;
		}

		bool AsksRaw(std::uint32_t a_request) { return a_request % 2 == 0; }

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

		/** @brief In pixels. Injected input has no device: null. */
		struct AbsolutePosition
		{
			HANDLE device = nullptr;
			double x = 0.0, y = 0.0;
		};

		struct Worker
		{
			HWND window = nullptr;
			HANDLE timer = nullptr;
			Sample sample;
			// Absolute-mode mice: each one's last position, and the fractions not yet given as counts.
			std::vector<AbsolutePosition> absolutes;
			double carryX = 0.0, carryY = 0.0;
			XInputGetState_t getState = nullptr;
			int pad = -1;
			int nextPadSlot = 0;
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

		std::int32_t TakeWhole(double& a_carry)
		{
			const auto whole = static_cast<std::int32_t>(a_carry);
			a_carry -= whole;
			return whole;
		}

		/** @brief a_foreground: whether this process had the foreground when the mouse moved. */
		void OnMouse(Worker& a_worker, HANDLE a_device, const RAWMOUSE& a_mouse, bool a_foreground)
		{
			auto& sample = a_worker.sample;
			std::int32_t dx = 0, dy = 0;
			if (a_mouse.usFlags & MOUSE_MOVE_ABSOLUTE) {
				// Tablets and remote sessions report positions, 0 to 65535 across the screen.
				const bool desktop = (a_mouse.usFlags & MOUSE_VIRTUAL_DESKTOP) != 0;
				const double width = GetSystemMetrics(desktop ? SM_CXVIRTUALSCREEN : SM_CXSCREEN);
				const double height = GetSystemMetrics(desktop ? SM_CYVIRTUALSCREEN : SM_CYSCREEN);
				const double x = a_mouse.lLastX / 65535.0 * width, y = a_mouse.lLastY / 65535.0 * height;
				auto& absolutes = a_worker.absolutes;
				if (const auto last = std::ranges::find(absolutes, a_device, &AbsolutePosition::device); last != absolutes.end()) {
					a_worker.carryX += x - last->x;
					a_worker.carryY += y - last->y;
					dx = TakeWhole(a_worker.carryX);
					dy = TakeWhole(a_worker.carryY);
					last->x = x;
					last->y = y;
				} else {
					absolutes.push_back({ a_device, x, y });
				}
			} else {
				dx = a_mouse.lLastX;
				dy = a_mouse.lLastY;
				a_worker.absolutes.clear();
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
			++sample.reports;
			if (!a_foreground)
				return;
			sample.x += dx;
			sample.y += dy;
			if (flags & RI_MOUSE_WHEEL)
				sample.wheel += static_cast<SHORT>(a_mouse.usButtonData);
		}

		/** @brief One bit each, in the order of OnMouse's. */
		std::uint8_t ButtonsDown()
		{
			constexpr std::array<int, 5> kKeys{ VK_LBUTTON, VK_RBUTTON, VK_MBUTTON, VK_XBUTTON1, VK_XBUTTON2 };
			std::uint8_t down = 0;
			for (std::size_t i = 0; i < kKeys.size(); ++i)
				if (GetAsyncKeyState(kKeys[i]) & 0x8000)
					down |= static_cast<std::uint8_t>(1u << i);
			return down;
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
						// Windows marks each report as it arrives. The focus may have changed since.
						const bool inForeground = GET_RAWINPUT_CODE_WPARAM(message.wParam) == RIM_INPUT;
						if (input->header.dwType == RIM_TYPEMOUSE)
							OnMouse(a_worker, input->header.hDevice, input->data.mouse, inForeground);
					}
				}
				DispatchMessageW(&message);
			}
		}

		void PollPad(Worker& a_worker, std::int64_t a_now)
		{
			auto& sample = a_worker.sample;
			if (!a_worker.getState)
				return;
			if (a_worker.pad < 0) {
				// XInput's read of an empty slot is slow and the mouse waits for it: look at one slot at a time, at all of them in a second.
				if (a_now - a_worker.lastPadScan < static_cast<std::int64_t>(Frequency() / XUSER_MAX_COUNT))
					return;
				a_worker.lastPadScan = a_now;
				const int slot = std::exchange(a_worker.nextPadSlot, (a_worker.nextPadSlot + 1) % static_cast<int>(XUSER_MAX_COUNT));
				XINPUT_STATE state{};
				if (a_worker.getState(slot, &state) != ERROR_SUCCESS)
					return;
				a_worker.pad = slot;
			}
			if (a_now - a_worker.lastPadPoll < static_cast<std::int64_t>(Frequency() / 1000.0))
				return;
			a_worker.lastPadPoll = a_now;
			XINPUT_STATE state{};
			++sample.padPolls;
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

		void TakeDevice(Worker& a_worker)
		{
			auto& state = Get();
			// The poll has not released the last one yet.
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
			sample.buttons = 0;
			if (!device || !sample.foreground)
				return;
			auto** vtable = *static_cast<void***>(device);
			using GetDeviceState = long (*)(void*, std::uint32_t, void*);
			MouseState read;
			CallDevice(device, kPoll);
			// Fails while the device is not acquired: after a focus change, until the game's next poll.
			if (reinterpret_cast<GetDeviceState>(vtable[kGetDeviceState])(device, sizeof(read), &read) < 0)
				return;
			++sample.fallbackReads;
			sample.x += read.x;
			sample.y += read.y;
			sample.wheel += read.z;
			for (std::size_t i = 0; i < 5; ++i)
				if (read.buttons[i] & 0x80)
					sample.buttons |= static_cast<std::uint8_t>(1u << i);
		}

		/** @brief Retakes the mouse's Raw Input target, or falls back after repeated losses. */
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
			++a_worker.sample.registrationLost;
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

		/** @brief Gives up the Raw Input registration, so DirectInput's Acquire can register. */
		void UseDirectInput(Worker& a_worker)
		{
			auto& state = Get();
			const RAWINPUTDEVICE device{ 0x01, 0x02, RIDEV_REMOVE, nullptr };
			if (a_worker.sample.source == Source::RawInput)
				RegisterRawInputDevices(&device, 1, sizeof(device));
			a_worker.sample.bySetting = true;
			state.source.store(Source::DirectInput, std::memory_order_release);
			a_worker.sample.source = Source::DirectInput;
			logger::info("[Input] the mouse is read with DirectInput at 1 kHz (Camera Latency Fix setting)");
		}

		/** @brief Registers again. The game's poll has unacquired the DirectInput mouse, which removed the registration. */
		void UseRawInput(Worker& a_worker, std::int64_t a_now)
		{
			a_worker.sample.bySetting = false;
			a_worker.losses.clear();
			a_worker.loggedFallback = false;
			a_worker.lastCheck = a_now;
			if (!a_worker.window || !Register(a_worker.window)) {
				Fallback(a_worker, fmt::format("RegisterRawInputDevices failed (error {})", GetLastError()).c_str());
				return;
			}
			Get().source.store(Source::RawInput, std::memory_order_release);
			a_worker.sample.source = Source::RawInput;
			logger::info("[Input] the mouse is read with Raw Input (Camera Latency Fix setting)");
		}

		void Step(Worker& a_worker)
		{
			auto& state = Get();
			auto& sample = a_worker.sample;
			const auto now = Util::ClockTicks();
			const double frequency = Frequency();

			const HWND foreground = GetForegroundWindow();
			DWORD process = 0;
			if (foreground)
				GetWindowThreadProcessId(foreground, &process);
			const bool wasForeground = sample.foreground;
			sample.foreground = process == GetCurrentProcessId();
			if (!sample.foreground && wasForeground) {
				a_worker.absolutes.clear();
				sample.buttons = 0;
			}

			ReadMessages(a_worker);
			// The buttons are tracked without the focus too, so a click on the game's window counts. But Windows keeps an elevated window's input from this
			// process, so a release there never arrives.
			if (sample.foreground && !wasForeground)
				sample.buttons &= ButtonsDown();

			// The stick holds its value between polls, so the old value counts up to now.
			const double seconds = a_worker.lastStep ? static_cast<double>(now - a_worker.lastStep) / frequency : 0.0;
			a_worker.lastStep = now;
			sample.stickIntegralX += sample.stickX * seconds;
			sample.stickIntegralY += sample.stickY * seconds;
			PollPad(a_worker, now);

			TakeDevice(a_worker);
			if (const auto asked = state.asked.load(std::memory_order_acquire); asked != state.applied.load(std::memory_order_relaxed)) {
				if (AsksRaw(asked))
					UseRawInput(a_worker, now);
				else
					UseDirectInput(a_worker);
				state.applied.store(asked, std::memory_order_release);
			}
			if (sample.source == Source::DirectInput)
				ReadFallback(a_worker);
			else if (now - a_worker.lastCheck >= static_cast<std::int64_t>(frequency)) {
				a_worker.lastCheck = now;
				CheckRegistration(a_worker, now);
			}

			if (!sample.foreground || now - a_worker.lastClipCheck >= static_cast<std::int64_t>(frequency / 200.0)) {
				a_worker.lastClipCheck = now;
				CursorGate::KeepInside();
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
			worker.lastCheck = Util::ClockTicks();

			if (const auto module = LoadLibraryW(L"xinput1_4.dll"))
				worker.getState = reinterpret_cast<XInputGetState_t>(GetProcAddress(module, "XInputGetState"));
			if (!worker.getState)
				logger::warn("[Input] input thread: no XInput library; gamepad look is not read between polls");

			worker.timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
			if (!worker.timer)
				worker.timer = CreateWaitableTimerW(nullptr, FALSE, nullptr);
			state.published.Store(worker.sample);

			for (;;) {
				const bool fast = worker.sample.padConnected || worker.sample.source == Source::DirectInput;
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

		void Wake()
		{
			if (const auto wake = Get().wake)
				SetEvent(wake);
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
			RenderGraph::Fatal("input thread", "CreateThread failed");
	}

	bool Running() { return Read().source != Source::None; }

	Sample Read() { return Get().published.Load(); }

	void StickIntegralAt(const Sample& a_sample, std::int64_t a_time, double& a_x, double& a_y)
	{
		const double seconds = a_time > a_sample.time ? static_cast<double>(a_time - a_sample.time) / Frequency() : 0.0;
		a_x = a_sample.stickIntegralX + a_sample.stickX * seconds;
		a_y = a_sample.stickIntegralY + a_sample.stickY * seconds;
	}

	void SetRawInput(bool a_rawInput)
	{
		auto& state = Get();
		const auto asked = state.asked.load(std::memory_order_relaxed);
		if (AsksRaw(asked) == a_rawInput)
			return;
		// Unacquire removes the mouse's Raw Input registration, so it goes before the thread registers.
		if (a_rawInput && std::exchange(state.acquired, false))
			CallDevice(state.givenDevice, kUnacquire);
		state.asked.store(asked + 1, std::memory_order_release);
		Wake();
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
			if (auto* unused = state.newDevice.exchange(a_device, std::memory_order_acq_rel))
				CallDevice(unused, kRelease);
		}
		// Not while the thread is still switching, when it removes or makes its Raw Input registration. By the request's number and not by the source: the
		// thread may be at work on a request that was taken back since.
		const bool switching = state.applied.load(std::memory_order_acquire) != state.asked.load(std::memory_order_relaxed);
		// DI_OK (0) and S_FALSE (1, already acquired) are success, as the engine takes them.
		if (!switching && state.source.load(std::memory_order_acquire) == Source::DirectInput)
			state.acquired = CallDevice(a_device, kAcquire) <= 1;
	}

}
