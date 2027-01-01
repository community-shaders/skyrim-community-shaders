#include "PCH.h"

#include "Input/CursorGate.h"

#include "GameExit.h"
#include "Input/CursorClip.h"
#include "Utils/Modules.h"
#include "Utils/RealignedEntry.h"
#include "Utils/Switches.h"

#include <detours/detours.h>

#include <atomic>
#include <mutex>

namespace Input::CursorGate
{
	namespace
	{
		decltype(&::ClipCursor) g_clipCursor = nullptr;
		decltype(&::SetCursorPos) g_setCursorPos = nullptr;
		decltype(&::ShowCursor) g_showCursor = nullptr;
		decltype(&::SetCapture) g_setCapture = nullptr;
		decltype(&::SetForegroundWindow) g_setForegroundWindow = nullptr;
		decltype(&::SetActiveWindow) g_setActiveWindow = nullptr;
		decltype(&::SetFocus) g_setFocus = nullptr;
		decltype(&::BringWindowToTop) g_bringWindowToTop = nullptr;
		decltype(&::ShowWindow) g_showWindow = nullptr;
		decltype(&::SetWindowPos) g_setWindowPos = nullptr;

		struct Shared
		{
			std::atomic<HWND> window{ nullptr };
			std::atomic<DWORD> thread{ 0 };
			std::atomic<bool> background{ false };  // opened with CS_WINDOW_BACKGROUND=1, and nobody has given it the focus yet
			std::atomic<bool> hadFocus{ false };
			std::atomic<bool> hidden{ false };                 // by the callers' display count
			std::atomic<bool> sizing{ false }, menu{ false };  // Windows' own loops for the frame and the system menu
			std::atomic<bool> clipAllowed{ false }, menuCursor{ false };
			std::atomic<bool> keptInside{ false };  // the gate's clip was in place when last looked at. The exit reads it without the lock
			std::mutex mutex;                       // for the rest, so a release never misses a clip being set
			bool confined = false;                  // by any code of the process
			RECT clip{};                            // as Windows took it
			CursorClip::Held held;                  // the gate's own
		};

		/** @brief The window thread's own. */
		struct Cursor
		{
			bool known = false;
			int count = 0;  // the display count the callers see
			int shown = 0;  // the one Windows has
			bool captured = false;
			LONG_PTR addedStyle = 0;  // extended style bits the window did not have
		};

		Shared& Get()
		{
			static Shared shared;
			return shared;
		}

		Cursor& WindowCursor()
		{
			static Cursor cursor;
			return cursor;
		}

		constexpr LONG_PTR kBackgroundStyle = WS_EX_NOACTIVATE | WS_EX_APPWINDOW;  // the second keeps the task bar button the first removes

		bool ProcessFocused()
		{
			DWORD process = 0;
			if (const HWND foreground = GetForegroundWindow())
				GetWindowThreadProcessId(foreground, &process);
			return process == GetCurrentProcessId();
		}

		bool Focused()
		{
			const HWND window = Get().window.load(std::memory_order_acquire);
			return window ? GetForegroundWindow() == window : ProcessFocused();
		}

		bool OnWindowThread() { return Get().thread.load(std::memory_order_acquire) == GetCurrentThreadId(); }

		/** @brief Under the mutex. */
		void SetHeld(const CursorClip::Held& a_held)
		{
			Get().held = a_held;
			Get().keptInside.store(a_held.held, std::memory_order_release);
		}

		void ReleaseIfUnfocused()
		{
			auto& shared = Get();
			std::scoped_lock lock(shared.mutex);
			if (!shared.confined || Focused())
				return;
			shared.confined = false;
			SetHeld({});
			RECT current{};
			if (GetClipCursor(&current) && EqualRect(&current, &shared.clip))
				g_clipCursor(nullptr);
		}

		void LogHeld(const char* a_call, void* a_caller)
		{
			static std::mutex s_mutex;
			static std::vector<const char*> s_logged;
			{
				std::scoped_lock lock(s_mutex);
				if (std::ranges::find(s_logged, a_call) != s_logged.end())
					return;
				s_logged.push_back(a_call);
			}
			logger::info("[Cursor] {} held back while the game's window is unfocused; first caller {}", a_call, Util::ModuleOffset(a_caller));
		}

		// The whole process calls these detours, so each is entered through Util::kRealigned, which gives it a_caller.

		BOOL ClipCursorHook(void* a_caller, const RECT* a_rect)
		{
			auto& shared = Get();
			if (!a_rect) {
				if (!Focused()) {
					// Another process may have confined the cursor meanwhile, and that clip is not this one's to release.
					ReleaseIfUnfocused();
					return TRUE;
				}
				std::scoped_lock lock(shared.mutex);
				shared.confined = false;
				const BOOL done = g_clipCursor(nullptr);
				// What the gate asked for stays in held, so it takes the clip again only once the cursor has left the window.
				if (done)
					shared.keptInside.store(false, std::memory_order_release);
				return done;
			}
			if (!Focused()) {
				LogHeld("ClipCursor", a_caller);
				return TRUE;
			}
			BOOL done;
			{
				std::scoped_lock lock(shared.mutex);
				done = g_clipCursor(a_rect);
				if (done)
					shared.confined = GetClipCursor(&shared.clip);
			}
			// The focus may have left between the check and the call.
			ReleaseIfUnfocused();
			return done;
		}

		BOOL SetCursorPosHook(void* a_caller, int a_x, int a_y)
		{
			if (Focused())
				return g_setCursorPos(a_x, a_y);
			LogHeld("SetCursorPos", a_caller);
			return TRUE;
		}

		/** @brief Only a change to the display count tells it. Window thread. */
		void LearnCount()
		{
			auto& cursor = WindowCursor();
			if (cursor.known)
				return;
			const int shown = g_showCursor(TRUE);
			cursor.shown = g_showCursor(FALSE);
			cursor.count = shown - 1;
			cursor.known = true;
			Get().hidden.store(cursor.count < 0, std::memory_order_release);
		}

		/** @brief Brings Windows' display count to the callers', or to a visible one while the window is unfocused. Window thread. */
		void ApplyCount()
		{
			auto& cursor = WindowCursor();
			if (!cursor.known)
				return;
			const int target = Focused() ? cursor.count : std::max(cursor.count, 0);
			// A caller outside the detour could move the count too, so a step that changes nothing ends the loop.
			while (cursor.shown != target) {
				const int next = g_showCursor(cursor.shown < target);
				if (next == cursor.shown)
					break;
				cursor.shown = next;
			}
		}

		int ShowCursorHook(void* a_caller, BOOL a_show)
		{
			// The count belongs to a thread's input queue, and only the window thread's decides over the game's window.
			if (!OnWindowThread())
				return g_showCursor(a_show);
			auto& cursor = WindowCursor();
			LearnCount();
			cursor.count += a_show ? 1 : -1;
			Get().hidden.store(cursor.count < 0, std::memory_order_release);
			if (!a_show && cursor.count < 0 && !Focused())
				LogHeld("ShowCursor", a_caller);
			ApplyCount();
			return cursor.count;
		}

		HWND SetCaptureHook(void* a_caller, HWND a_window)
		{
			if (!ProcessFocused()) {
				LogHeld("SetCapture", a_caller);
				return GetCapture();
			}
			if (OnWindowThread())
				WindowCursor().captured = a_window != nullptr;
			return g_setCapture(a_window);
		}

		/** @brief A call that would take the focus for the game's window from another process. */
		bool Steals(HWND a_window)
		{
			auto& shared = Get();
			const HWND window = shared.window.load(std::memory_order_acquire);
			if (!window || !a_window || (a_window != window && !IsChild(window, a_window)) || ProcessFocused())
				return false;
			return shared.background.load(std::memory_order_acquire) || shared.hadFocus.load(std::memory_order_acquire);
		}

		template <class Result>
		Result TakeFocus(Result(WINAPI* a_real)(HWND), const char* a_call, void* a_caller, HWND a_window)
		{
			if (!Steals(a_window))
				return a_real(a_window);
			LogHeld(a_call, a_caller);
			return {};
		}

		BOOL SetForegroundWindowHook(void* a_caller, HWND a_window) { return TakeFocus(g_setForegroundWindow, "SetForegroundWindow", a_caller, a_window); }
		HWND SetActiveWindowHook(void* a_caller, HWND a_window) { return TakeFocus(g_setActiveWindow, "SetActiveWindow", a_caller, a_window); }
		HWND SetFocusHook(void* a_caller, HWND a_window) { return TakeFocus(g_setFocus, "SetFocus", a_caller, a_window); }
		BOOL BringWindowToTopHook(void* a_caller, HWND a_window) { return TakeFocus(g_bringWindowToTop, "BringWindowToTop", a_caller, a_window); }

		BOOL ShowWindowHook(void* a_caller, HWND a_window, int a_command)
		{
			if (!Steals(a_window))
				return g_showWindow(a_window, a_command);
			// The same change without the focus. Windows has none for SW_SHOWMAXIMIZED, which passes. The rest take no focus.
			int quiet = SW_SHOWNOACTIVATE;
			switch (a_command) {
			case SW_SHOWNORMAL:
			case SW_SHOWDEFAULT:
			case SW_RESTORE:
				break;
			case SW_SHOW:
				quiet = SW_SHOWNA;
				break;
			case SW_SHOWMINIMIZED:
				quiet = SW_SHOWMINNOACTIVE;
				break;
			default:
				return g_showWindow(a_window, a_command);
			}
			LogHeld("ShowWindow", a_caller);
			const BOOL visible = IsWindowVisible(a_window);
			const bool background = Get().background.load(std::memory_order_acquire);
			if (!background || a_command == SW_SHOWMINIMIZED || a_command == SW_RESTORE)
				g_showWindow(a_window, quiet);
			if (background && a_command != SW_SHOWMINIMIZED)
				g_setWindowPos(a_window, HWND_BOTTOM, 0, 0, 0, 0, SWP_SHOWWINDOW | SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
			return visible;
		}

		BOOL SetWindowPosHook(void* a_caller, HWND a_window, HWND a_after, int a_x, int a_y, int a_width, int a_height, UINT a_flags)
		{
			if (Steals(a_window)) {
				if (!(a_flags & SWP_NOACTIVATE))
					LogHeld("SetWindowPos", a_caller);
				a_flags |= SWP_NOACTIVATE;
				if (Get().background.load(std::memory_order_acquire))
					a_flags |= SWP_NOZORDER;
			}
			return g_setWindowPos(a_window, a_after, a_x, a_y, a_width, a_height, a_flags);
		}

		// The engine opens the keyboard and the mouse for GetActiveWindow(), which is null while another process has the focus. They would then read the
		// keys typed in other windows, so the engine gets its own window there.
		thread_local bool t_openingDevice = false;
		decltype(&::GetActiveWindow) g_getActiveWindow = nullptr;

		HWND WINAPI EngineGetActiveWindow()
		{
			const HWND active = g_getActiveWindow();
			return active || !t_openingDevice ? active : Get().window.load(std::memory_order_acquire);
		}

		/** @brief The two devices' Initialize, and the mouse's Reinitialize. */
		template <class Device, class... Args>
		struct OpenDevice
		{
			static void thunk(Device* a_device, Args... a_args)
			{
				t_openingDevice = true;
				func(a_device, a_args...);
				t_openingDevice = false;
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		void InstallDeviceHooks()
		{
			g_getActiveWindow = &::GetActiveWindow;
			const auto previous = SKSE::PatchIAT(&EngineGetActiveWindow, "user32.dll", "GetActiveWindow");
			if (!previous) {
				logger::warn("[Cursor] the game's GetActiveWindow import was not found: a game started without the focus reads the keyboard in the background");
				return;
			}
			g_getActiveWindow = reinterpret_cast<decltype(g_getActiveWindow)>(previous);
			stl::write_vfunc<0x1, OpenDevice<RE::BSWin32KeyboardDevice>>(RE::VTABLE_BSWin32KeyboardDevice[0]);
			stl::write_vfunc<0x1, OpenDevice<RE::BSWin32MouseDevice>>(RE::VTABLE_BSWin32MouseDevice[0]);
			stl::write_vfunc<0x9, OpenDevice<RE::BSWin32MouseDevice, bool>>(RE::VTABLE_BSWin32MouseDevice[0]);
		}

		/** @brief The user chose the window, so Windows treats it as any other from now on. Window thread. */
		void LeaveBackground(HWND a_window)
		{
			if (Get().background.exchange(false, std::memory_order_acq_rel))
				SetWindowLongPtrW(a_window, GWL_EXSTYLE, GetWindowLongPtrW(a_window, GWL_EXSTYLE) & ~WindowCursor().addedStyle);
		}

		void Gained(HWND a_window)
		{
			auto& shared = Get();
			shared.hadFocus.store(true, std::memory_order_release);
			LeaveBackground(a_window);
			LearnCount();
			ApplyCount();
		}

		void Lost(HWND a_window)
		{
			ReleaseIfUnfocused();
			ApplyCount();
			if (std::exchange(WindowCursor().captured, false) && GetCapture() == a_window)
				ReleaseCapture();
		}
	}

	void Install()
	{
		InstallDeviceHooks();
		Get().background.store(Switches::On("CS_WINDOW_BACKGROUND"), std::memory_order_release);
		const HMODULE user = GetModuleHandleW(L"user32.dll");
		LONG result = user ? DetourTransactionBegin() : ERROR_MOD_NOT_FOUND;
		if (result == NO_ERROR) {
			DetourUpdateThread(GetCurrentThread());
			const auto attach = [&](auto& a_real, auto a_hook, const char* a_name) {
				a_real = reinterpret_cast<std::remove_reference_t<decltype(a_real)>>(GetProcAddress(user, a_name));
				if (result == NO_ERROR)
					result = a_real ? DetourAttach(reinterpret_cast<PVOID*>(&a_real), reinterpret_cast<PVOID>(a_hook)) : ERROR_PROC_NOT_FOUND;
			};
			attach(g_clipCursor, Util::kRealigned<&ClipCursorHook>, "ClipCursor");
			attach(g_setCursorPos, Util::kRealigned<&SetCursorPosHook>, "SetCursorPos");
			attach(g_showCursor, Util::kRealigned<&ShowCursorHook>, "ShowCursor");
			attach(g_setCapture, Util::kRealigned<&SetCaptureHook>, "SetCapture");
			attach(g_setForegroundWindow, Util::kRealigned<&SetForegroundWindowHook>, "SetForegroundWindow");
			attach(g_setActiveWindow, Util::kRealigned<&SetActiveWindowHook>, "SetActiveWindow");
			attach(g_setFocus, Util::kRealigned<&SetFocusHook>, "SetFocus");
			attach(g_bringWindowToTop, Util::kRealigned<&BringWindowToTopHook>, "BringWindowToTop");
			attach(g_showWindow, Util::kRealigned<&ShowWindowHook>, "ShowWindow");
			attach(g_setWindowPos, Util::kRealigned<&SetWindowPosHook>, "SetWindowPos");
			if (result == NO_ERROR)
				result = DetourTransactionCommit();
			else
				DetourTransactionAbort();
		}
		if (result == NO_ERROR) {
			GameExit::OnExit([] {
				if (Get().keptInside.exchange(false, std::memory_order_acq_rel))
					g_clipCursor(nullptr);
			});
			logger::info("[Cursor] the game acts on the cursor only while its window has the focus{}",
				Get().background.load(std::memory_order_acquire) ? "; CS_WINDOW_BACKGROUND=1: the window opens behind the others" : "");
		} else {
			// What the rest of the gate asks is whether these are null.
			g_clipCursor = nullptr;
			g_setCursorPos = nullptr;
			g_showCursor = nullptr;
			g_setCapture = nullptr;
			g_setForegroundWindow = nullptr;
			g_setActiveWindow = nullptr;
			g_setFocus = nullptr;
			g_bringWindowToTop = nullptr;
			g_showWindow = nullptr;
			g_setWindowPos = nullptr;
			logger::error("[Cursor] the cursor functions could not be detoured (error {}): other code can act on the cursor while the game is unfocused", result);
		}
	}

	std::optional<LRESULT> HandleMessage(HWND a_window, UINT a_message, WPARAM a_wParam, LPARAM a_lParam)
	{
		auto& shared = Get();
		// Not detoured, so the functions behind this are null.
		if (!g_clipCursor)
			return std::nullopt;
		const bool background = shared.background.load(std::memory_order_acquire);
		switch (a_message) {
		case WM_NCCREATE:
			shared.thread.store(GetCurrentThreadId(), std::memory_order_release);
			shared.window.store(a_window, std::memory_order_release);
			if (background) {
				const auto style = GetWindowLongPtrW(a_window, GWL_EXSTYLE);
				WindowCursor().addedStyle = kBackgroundStyle & ~style;
				SetWindowLongPtrW(a_window, GWL_EXSTYLE, style | kBackgroundStyle);
			}
			break;
		case WM_NCDESTROY:
			if (shared.window.load(std::memory_order_acquire) == a_window)
				shared.window.store(nullptr, std::memory_order_release);
			break;
		case WM_ENTERSIZEMOVE:
		case WM_EXITSIZEMOVE:
			shared.sizing.store(a_message == WM_ENTERSIZEMOVE, std::memory_order_release);
			break;
		case WM_ENTERMENULOOP:
		case WM_EXITMENULOOP:
			shared.menu.store(a_message == WM_ENTERMENULOOP, std::memory_order_release);
			break;
		case WM_STYLECHANGING:
			if (background && static_cast<int>(a_wParam) == GWL_EXSTYLE)
				reinterpret_cast<STYLESTRUCT*>(a_lParam)->styleNew |= static_cast<DWORD>(kBackgroundStyle);
			break;
		case WM_MOUSEACTIVATE:
			// A click on a WS_EX_NOACTIVATE window makes it active within the game only. Taking the foreground first makes this an ordinary activation, whose
			// messages the game's other handlers get while the window has the focus.
			if (background && !Focused()) {
				LeaveBackground(a_window);
				TakeForeground();
				return MA_ACTIVATE;
			}
			break;
		case WM_NCACTIVATE:
		case WM_ACTIVATE:
		case WM_ACTIVATEAPP:
		case WM_SETFOCUS:
		case WM_KILLFOCUS:
			if (Focused())
				Gained(a_window);
			else
				Lost(a_window);
			break;
		case WM_SETCURSOR:
			// The engine's window class has no cursor of its own.
			if (reinterpret_cast<HWND>(a_wParam) == a_window && LOWORD(a_lParam) == HTCLIENT && !Focused()) {
				ApplyCount();
				SetCursor(LoadCursorW(nullptr, MAKEINTRESOURCEW(32512)));  // IDC_ARROW
				return TRUE;
			}
			break;
		}
		return std::nullopt;
	}

	void KeepInside()
	{
		// Not detoured, so the functions behind this are null.
		if (!g_clipCursor)
			return;
		ReleaseIfUnfocused();
		auto& shared = Get();
		const HWND window = shared.window.load(std::memory_order_acquire);
		// Windows moves or sizes the window, or shows its system menu: the user needs the cursor outside.
		const bool windowLoop = shared.sizing.load(std::memory_order_acquire) || shared.menu.load(std::memory_order_acquire);
		const bool hidden = shared.hidden.load(std::memory_order_acquire) || shared.menuCursor.load(std::memory_order_acquire);
		{
			std::scoped_lock lock(shared.mutex);
			CursorClip::Facts facts;
			facts.wanted = window && GetForegroundWindow() == window && shared.clipAllowed.load(std::memory_order_acquire) && hidden && !windowLoop && !IsIconic(window);
			if (!facts.wanted && !shared.held.held)
				return;
			if (facts.wanted) {
				RECT rect{};
				facts.wanted = GetClientRect(window, &rect);
				POINT topLeft{ rect.left, rect.top }, bottomRight{ rect.right, rect.bottom };
				facts.wanted = facts.wanted && ClientToScreen(window, &topLeft) && ClientToScreen(window, &bottomRight);
				facts.client = { topLeft.x, topLeft.y, bottomRight.x, bottomRight.y };
				facts.wanted = facts.wanted && !IsRectEmpty(&facts.client);
			}
			// Neither is known on the secure desktop (a lock screen, a UAC prompt).
			if (!GetClipCursor(&facts.clip) || !GetCursorPos(&facts.cursor))
				return;
			// Any program can replace or drop the clip without a message.
			shared.keptInside.store(shared.held.held && EqualRect(&facts.clip, &shared.held.taken), std::memory_order_release);
			for (const int button : { VK_LBUTTON, VK_RBUTTON, VK_MBUTTON })
				facts.buttonDown = facts.buttonDown || (GetAsyncKeyState(button) & 0x8000);

			switch (CursorClip::Decide(shared.held, facts)) {
			case CursorClip::Action::Keep:
				return;
			case CursorClip::Action::Forget:
				SetHeld({});
				return;
			case CursorClip::Action::Take:
				if (!g_clipCursor(&facts.client) || !GetClipCursor(&shared.clip))
					return;
				shared.confined = true;
				SetHeld({ true, facts.client, shared.clip });
				break;
			case CursorClip::Action::Release:
				g_clipCursor(nullptr);
				shared.confined = false;
				SetHeld({});
				return;
			}
		}
		// The focus may have left between the check and the call.
		ReleaseIfUnfocused();
	}

	void AllowClip(bool a_allowed) { Get().clipAllowed.store(a_allowed, std::memory_order_release); }

	void SetMenuCursor(bool a_shown) { Get().menuCursor.store(a_shown, std::memory_order_release); }

	bool Confined() { return Get().keptInside.load(std::memory_order_acquire); }

	bool TakeForeground()
	{
		const HWND window = Get().window.load(std::memory_order_acquire);
		return window && (g_setForegroundWindow ? g_setForegroundWindow : &::SetForegroundWindow)(window);
	}
}
