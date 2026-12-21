#pragma once

#include <optional>

/**
 * @brief The one owner of the process's effect on the mouse cursor and on which window has the focus.
 *
 * The cursor belongs to whoever uses the computer, and Windows lets any process confine, move or hide it whatever window has the
 * focus. The engine, other SKSE plugins, overlays and CS itself all do: SSE Display Tweaks, for one, confines the cursor to the game's
 * window at every size or position change, and does not ask who has the focus. So the calls are detoured in user32 itself, where every
 * module's calls arrive, and act only while the game's window is the foreground window:
 *  - ClipCursor and SetCursorPos are dropped while it is not. Whoever confines the cursor does so again when the window is activated.
 *  - ShowCursor's count is kept for the callers, but the count Windows sees never hides the cursor over an unfocused window.
 *  - SetCapture is dropped while another process has the focus.
 *  - Losing the focus releases what was confined or captured.
 *
 * The engine's keyboard and mouse are opened so that they read only while the window has the focus, also when it opened without it.
 *
 * The same holds for the focus: once the window has had it, the game's own calls cannot take it back from another process. Clicking the
 * window, the task bar and Alt+Tab still do. With CS_WINDOW_BACKGROUND=1 that is so from the start: the window opens behind the others,
 * and Windows does not hand it the focus when another window closes.
 */
namespace Input::CursorGate
{
	/** @brief Attaches the detours. Before the game makes its window. */
	void Install();

	/** @brief The game's window proc, first of all handlers. The answer when the message was handled here. Window thread. */
	std::optional<LRESULT> HandleMessage(HWND a_window, UINT a_message, WPARAM a_wParam, LPARAM a_lParam);

	/** @brief Releases the cursor if this process still confines it while the game's window is not the foreground window. Any thread. */
	void ReleaseIfUnfocused();

	/** @brief Asks Windows for the focus on purpose (a click, or a test's step). False when Windows refuses. Any thread. */
	bool TakeForeground();
}
