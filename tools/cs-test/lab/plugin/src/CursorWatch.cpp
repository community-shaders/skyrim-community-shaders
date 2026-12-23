#include "CursorWatch.h"

#include <Windows.h>
#define DIRECTINPUT_VERSION 0x0800
#include <dinput.h>
#include <intrin.h>

#include <cstdint>
#include <cstdio>
#include <map>
#include <mutex>

namespace CursorWatch
{
	namespace
	{
		std::wstring g_path;
		std::mutex g_mutex;
		std::map<std::string, std::uint64_t> g_counts;

		decltype(&ClipCursor) g_clipCursor = nullptr;
		decltype(&SetCursorPos) g_setCursorPos = nullptr;
		decltype(&SetCapture) g_setCapture = nullptr;
		decltype(&ShowCursor) g_showCursor = nullptr;
		decltype(&SetCursor) g_setCursor = nullptr;
		decltype(&SetForegroundWindow) g_setForegroundWindow = nullptr;
		decltype(&SetActiveWindow) g_setActiveWindow = nullptr;
		decltype(&SetFocus) g_setFocus = nullptr;
		decltype(&BringWindowToTop) g_bringWindowToTop = nullptr;
		decltype(&ShowWindow) g_showWindow = nullptr;
		decltype(&SetWindowPos) g_setWindowPos = nullptr;
		using SetCooperativeLevel_t = HRESULT(WINAPI*)(IDirectInputDevice8A*, HWND, DWORD);
		using Acquire_t = HRESULT(WINAPI*)(IDirectInputDevice8A*);
		SetCooperativeLevel_t g_setCooperativeLevel = nullptr;
		Acquire_t g_acquire = nullptr;

		bool Focused()
		{
			DWORD process = 0;
			if (const HWND window = GetForegroundWindow())
				GetWindowThreadProcessId(window, &process);
			return process == GetCurrentProcessId();
		}

		std::string Place(void* a_address)
		{
			HMODULE module = nullptr;
			char name[MAX_PATH] = "?";
			if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCSTR>(a_address), &module))
				return "?";
			GetModuleFileNameA(module, name, MAX_PATH);
			std::string text(name);
			char offset[32];
			std::snprintf(offset, sizeof(offset), "+0x%llX", static_cast<unsigned long long>(static_cast<char*>(a_address) - reinterpret_cast<char*>(module)));
			return text.substr(text.find_last_of('\\') + 1) + offset;
		}

		std::string Text(const RECT& a_rect)
		{
			char text[80];
			std::snprintf(text, sizeof(text), "%ld,%ld,%ld,%ld", a_rect.left, a_rect.top, a_rect.right, a_rect.bottom);
			return text;
		}

		std::string Clip()
		{
			RECT rect{};
			GetClipCursor(&rect);
			return Text(rect);
		}

		std::string Class(HWND a_window)
		{
			char name[80] = "none";
			if (a_window)
				GetClassNameA(a_window, name, sizeof(name));
			return name;
		}

		/** @brief One call. a_effect groups calls that do the same; a_detail is only written, and groups only calls without a caller. */
		void Note(const char* a_api, void* a_caller, bool a_focused, const std::string& a_effect, const std::string& a_detail)
		{
			const std::string caller = a_caller ? Place(a_caller) : "";
			std::scoped_lock lock(g_mutex);
			// A change of the foreground window has no caller. Each window's first one is written, so a mod's window doesn't hide the game's.
			auto count = ++g_counts[std::string(a_api) + '|' + (a_caller ? caller : a_detail) + '|' + a_effect + (a_focused ? "|1" : "|0")];
			const auto total = count;
			while (count >= 10 && count % 10 == 0)
				count /= 10;
			if (count != 1)
				return;
			std::string stack;
			if (total == 1 && a_caller) {
				void* frames[12]{};
				const auto found = CaptureStackBackTrace(2, 12, frames, nullptr);
				for (USHORT i = 0; i < found; ++i)
					stack += (i ? " " : "") + Place(frames[i]);
			}
			FILE* file = nullptr;
			if (_wfopen_s(&file, g_path.c_str(), L"ab") != 0 || !file)
				return;
			SYSTEMTIME now{};
			GetLocalTime(&now);
			std::fprintf(file,
				"{\"time\": \"%02u:%02u:%02u.%03u\", \"api\": \"%s\", \"caller\": \"%s\", \"focus\": %s, \"effect\": \"%s\", \"detail\": \"%s\", "
				"\"thread\": %lu, \"count\": %llu, \"stack\": \"%s\"}\n",
				now.wHour, now.wMinute, now.wSecond, now.wMilliseconds, a_api, caller.c_str(), a_focused ? "true" : "false", a_effect.c_str(), a_detail.c_str(),
				GetCurrentThreadId(), static_cast<unsigned long long>(total), stack.c_str());
			std::fclose(file);
		}

		BOOL WINAPI ClipCursorHook(const RECT* a_rect)
		{
			const bool focused = Focused();
			const auto before = Clip();
			const BOOL done = g_clipCursor(a_rect);
			const auto error = GetLastError();
			const auto after = Clip();
			Note("ClipCursor", _ReturnAddress(), focused, !a_rect ? "release" : before == after ? "confine, no change" : "confine",
				(a_rect ? "rect " + Text(*a_rect) : std::string("no rect")) + ", clip " + before + " -> " + after + (done ? "" : ", failed"));
			SetLastError(error);
			return done;
		}

		BOOL WINAPI SetCursorPosHook(int a_x, int a_y)
		{
			Note("SetCursorPos", _ReturnAddress(), Focused(), "move", std::to_string(a_x) + "," + std::to_string(a_y));
			return g_setCursorPos(a_x, a_y);
		}

		HWND WINAPI SetCaptureHook(HWND a_window)
		{
			Note("SetCapture", _ReturnAddress(), Focused(), "capture", Class(a_window));
			return g_setCapture(a_window);
		}

		int WINAPI ShowCursorHook(BOOL a_show)
		{
			const bool focused = Focused();
			const int count = g_showCursor(a_show);
			Note("ShowCursor", _ReturnAddress(), focused, a_show ? (count < 0 ? "raise" : "show") : count < 0 ? "hide" : "lower", "display count " + std::to_string(count));
			return count;
		}

		HCURSOR WINAPI SetCursorHook(HCURSOR a_cursor)
		{
			// Only the call that hides: a window sets its cursor's shape at every mouse move over it.
			if (!a_cursor)
				Note("SetCursor", _ReturnAddress(), Focused(), "hide", "");
			return g_setCursor(a_cursor);
		}

		/** @brief Whether a mouse button is held over the window: the call then answers the user's click on it. */
		bool Clicked(HWND a_window)
		{
			POINT point{};
			return (GetAsyncKeyState(VK_LBUTTON) < 0 || GetAsyncKeyState(VK_RBUTTON) < 0 || GetAsyncKeyState(VK_MBUTTON) < 0) && GetCursorPos(&point) &&
			       WindowFromPoint(point) == a_window;
		}

		template <class Call>
		auto Window(const char* a_api, void* a_caller, HWND a_window, const std::string& a_detail, Call&& a_call)
		{
			const bool before = Focused();
			const bool clicked = Clicked(a_window);
			const auto result = a_call();
			const auto error = GetLastError();
			const bool after = Focused();
			Note(a_api, a_caller, before, before || !after ? "no foreground change" : clicked ? "takes the foreground for the user" : "takes the foreground", Class(a_window) + (a_detail.empty() ? "" : ", " + a_detail));
			SetLastError(error);
			return result;
		}

		BOOL WINAPI SetForegroundWindowHook(HWND a_window)
		{
			return Window("SetForegroundWindow", _ReturnAddress(), a_window, "", [&] { return g_setForegroundWindow(a_window); });
		}
		HWND WINAPI SetActiveWindowHook(HWND a_window)
		{
			return Window("SetActiveWindow", _ReturnAddress(), a_window, "", [&] { return g_setActiveWindow(a_window); });
		}
		HWND WINAPI SetFocusHook(HWND a_window)
		{
			return Window("SetFocus", _ReturnAddress(), a_window, "", [&] { return g_setFocus(a_window); });
		}
		BOOL WINAPI BringWindowToTopHook(HWND a_window)
		{
			return Window("BringWindowToTop", _ReturnAddress(), a_window, "", [&] { return g_bringWindowToTop(a_window); });
		}
		BOOL WINAPI ShowWindowHook(HWND a_window, int a_command)
		{
			return Window("ShowWindow", _ReturnAddress(), a_window, "command " + std::to_string(a_command), [&] { return g_showWindow(a_window, a_command); });
		}
		BOOL WINAPI SetWindowPosHook(HWND a_window, HWND a_after, int a_x, int a_y, int a_width, int a_height, UINT a_flags)
		{
			char detail[96];
			std::snprintf(detail, sizeof(detail), "%d,%d %dx%d flags 0x%X", a_x, a_y, a_width, a_height, a_flags);
			return Window("SetWindowPos", _ReturnAddress(), a_window, detail, [&] { return g_setWindowPos(a_window, a_after, a_x, a_y, a_width, a_height, a_flags); });
		}

		std::string DeviceName(IDirectInputDevice8A* a_device)
		{
			DIDEVICEINSTANCEA info{ sizeof(DIDEVICEINSTANCEA) };
			return SUCCEEDED(a_device->GetDeviceInfo(&info)) ? std::string(GET_DIDEVICE_TYPE(info.dwDevType) == DI8DEVTYPE_MOUSE ? "mouse" : "not a mouse") : "unknown device";
		}

		HRESULT WINAPI SetCooperativeLevelHook(IDirectInputDevice8A* a_device, HWND a_window, DWORD a_flags)
		{
			const HRESULT result = g_setCooperativeLevel(a_device, a_window, a_flags);
			Note("SetCooperativeLevel", _ReturnAddress(), Focused(), DeviceName(a_device) + (a_flags & DISCL_EXCLUSIVE ? ", exclusive" : ", shared") + (a_flags & DISCL_BACKGROUND ? ", background" : ", foreground"),
				"flags " + std::to_string(a_flags) + ", result " + std::to_string(result));
			return result;
		}

		HRESULT WINAPI AcquireHook(IDirectInputDevice8A* a_device)
		{
			const bool focused = Focused();
			const auto before = Clip();
			const HRESULT result = g_acquire(a_device);
			const auto after = Clip();
			Note("Acquire", _ReturnAddress(), focused, DeviceName(a_device) + (SUCCEEDED(result) ? "" : ", failed") + (before == after ? "" : ", clip changed"), "clip " + before + " -> " + after);
			return result;
		}

		/** @brief Whether a person gives the window the focus: a button or a window-switching key is held, or it is chosen in the task bar or switcher. */
		bool ByUser(const std::string& a_before)
		{
			for (const int key : { VK_LBUTTON, VK_RBUTTON, VK_MBUTTON, VK_MENU, VK_LWIN, VK_RWIN })
				if (GetAsyncKeyState(key) < 0)
					return true;
			return a_before == "Shell_TrayWnd" || a_before == "Shell_SecondaryTrayWnd" || a_before == "XamlExplorerHostIslandWindow" || a_before == "MultitaskingViewFrame";
		}

		void CALLBACK ForegroundChanged(HWINEVENTHOOK, DWORD, HWND a_window, LONG, LONG, DWORD, DWORD)
		{
			static bool s_ours = false;
			static std::string s_before;  // the class of the window that had the focus until now
			DWORD process = 0;
			if (a_window)
				GetWindowThreadProcessId(a_window, &process);
			const bool ours = process == GetCurrentProcessId();
			if (ours != s_ours)
				Note("foreground", nullptr, ours, !ours ? "lost" : ByUser(s_before) ? "gained by the user" : "gained", Class(a_window) + ", after " + s_before);
			s_ours = ours;
			s_before = Class(a_window);
		}

		DWORD WINAPI Follow(void*)
		{
			SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, nullptr, &ForegroundChanged, 0, 0, WINEVENT_OUTOFCONTEXT);
			ForegroundChanged(nullptr, 0, GetForegroundWindow(), 0, 0, 0, 0);
			MSG message;
			while (GetMessageW(&message, nullptr, 0, 0) > 0)
				DispatchMessageW(&message);
			return 0;
		}

		/** @brief The functions behind a DirectInput mouse's methods. Every ANSI device of the process, as the game's are, shares them. */
		void FindDirectInput(AttachFn a_attach)
		{
			const HMODULE module = GetModuleHandleW(L"dinput8.dll");
			const auto create = module ? reinterpret_cast<decltype(&DirectInput8Create)>(GetProcAddress(module, "DirectInput8Create")) : nullptr;
			IDirectInput8A* input = nullptr;
			IDirectInputDevice8A* device = nullptr;
			if (!create || FAILED(create(GetModuleHandleW(nullptr), DIRECTINPUT_VERSION, IID_IDirectInput8A, reinterpret_cast<void**>(&input), nullptr)))
				return;
			if (SUCCEEDED(input->CreateDevice(GUID_SysMouse, &device, nullptr))) {
				auto** methods = *reinterpret_cast<void***>(device);
				g_acquire = reinterpret_cast<Acquire_t>(methods[7]);
				g_setCooperativeLevel = reinterpret_cast<SetCooperativeLevel_t>(methods[13]);
				a_attach(reinterpret_cast<void**>(&g_acquire), reinterpret_cast<void*>(&AcquireHook), nullptr, "IDirectInputDevice8::Acquire");
				a_attach(reinterpret_cast<void**>(&g_setCooperativeLevel), reinterpret_cast<void*>(&SetCooperativeLevelHook), nullptr, "IDirectInputDevice8::SetCooperativeLevel");
				device->Release();
			}
			input->Release();
		}
	}

	void Attach(const std::wstring& a_path, AttachFn a_attach)
	{
		g_path = a_path;
		DeleteFileW(g_path.c_str());
		const auto user = [&](auto& a_real, auto a_hook, const char* a_name) {
			a_attach(reinterpret_cast<void**>(&a_real), reinterpret_cast<void*>(a_hook), L"user32.dll", a_name);
		};
		user(g_clipCursor, &ClipCursorHook, "ClipCursor");
		user(g_setCursorPos, &SetCursorPosHook, "SetCursorPos");
		user(g_setCapture, &SetCaptureHook, "SetCapture");
		user(g_showCursor, &ShowCursorHook, "ShowCursor");
		user(g_setCursor, &SetCursorHook, "SetCursor");
		user(g_setForegroundWindow, &SetForegroundWindowHook, "SetForegroundWindow");
		user(g_setActiveWindow, &SetActiveWindowHook, "SetActiveWindow");
		user(g_setFocus, &SetFocusHook, "SetFocus");
		user(g_bringWindowToTop, &BringWindowToTopHook, "BringWindowToTop");
		user(g_showWindow, &ShowWindowHook, "ShowWindow");
		user(g_setWindowPos, &SetWindowPosHook, "SetWindowPos");
		FindDirectInput(a_attach);
	}

	void Start()
	{
		if (const HANDLE thread = CreateThread(nullptr, 0, &Follow, nullptr, 0, nullptr))
			CloseHandle(thread);
	}
}
