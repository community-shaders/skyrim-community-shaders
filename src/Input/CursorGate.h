#pragma once

#include <optional>

/**
 * @brief The one owner of the process's effect on the mouse cursor and on which window has the focus.
 *
 * Windows lets any process confine, move or hide the cursor whatever window has the focus, and the engine, SKSE plugins (SSE Display Tweaks), overlays and
 * CS all do. So the calls are detoured in user32 itself, and act only while the game's window has the focus:
 * - ClipCursor, SetCursorPos and SetCapture are dropped otherwise, and losing the focus releases what was confined or captured.
 * - ShowCursor's count is kept for the callers, but never hides the cursor over an unfocused window.
 *
 * While the window has the focus and hides the cursor, the gate also confines the cursor to it, as DirectInput's exclusive mode did. The game's menus draw
 * a cursor from the mouse counts, so a Windows cursor outside the window would show as a second one.
 *
 * Once the window has had the focus, only its user can take it back from another process. With CS_WINDOW_BACKGROUND=1 that is so from the start: the window
 * opens behind the others. The engine's keyboard and mouse are opened to read only while the window has the focus, also when it opened without it.
 */
namespace Input::CursorGate
{
	/** @brief Before the game makes its window. */
	void Install();

	/** @brief Before all other handlers of the window. Gives the answer when the message was handled here. Window thread. */
	std::optional<LRESULT> HandleMessage(HWND a_window, UINT a_message, WPARAM a_wParam, LPARAM a_lParam);

	/**
	 * @brief The input thread, some hundred times a second: confines the cursor to the game's window or lets it go. Windows drops a clip without a
	 * message, and the window thread may be busy when the focus leaves.
	 */
	void KeepInside();

	/** @brief From the game's poll: false while the game shares the mouse with other programs (bBackgroundMouse), and before the first poll. */
	void AllowClip(bool a_allowed);

	/** @brief CS's menu shows the Windows cursor, which is confined to the window too. Any thread. */
	void SetMenuCursor(bool a_shown);

	/** @brief Whether the cursor is confined to the game's window by CS. Any thread. */
	bool Confined();

	/** @brief Takes the focus on purpose (a click, or a test's step). False when Windows refuses. Any thread. */
	bool TakeForeground();
}
