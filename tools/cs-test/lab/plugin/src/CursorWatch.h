#pragma once

#include <string>

/**
 * @brief Records what the game's process does to the mouse cursor and to the window focus, whichever module does it.
 *
 * The functions are detoured in user32 and dinput8 themselves, so a call is seen from the game, Community Shaders, another plugin
 * or a system DLL. Each distinct call (function, caller, effect, focused or not) is a JSON line in <SKSE folder>\CSTestLab-cursor.jsonl
 * the first time, then at each tenfold count. A line has "focus": whether a window of this process was the foreground window.
 * A WinEvent hook adds a line each time a window of this process becomes the foreground window, or stops being it.
 */
namespace CursorWatch
{
	using AttachFn = void (*)(void** a_real, void* a_hook, const wchar_t* a_module, const char* a_name);

	/** @brief Adds the detours to the open Detours transaction. */
	void Attach(const std::wstring& a_path, AttachFn a_attach);

	/** @brief Starts the thread that follows the foreground window. Call it once the detours are in. */
	void Start();
}
