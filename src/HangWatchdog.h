#pragma once

#include <cstdint>
#include <string_view>

// The render thread's watchdog, on a thread of its own. When no Present came for CS_HANG_WATCHDOG seconds (15 by default, 0 turns the
// reports off), it has the crash dump helper (CrashDump.h) write CommunityShaders-Hang-<time>.txt and .dmp beside the log: every thread's stack
// and a minidump. One report a stall, at most three a session.
//
// Shader compiles and attaching cells count as beats, so a cold shader cache or a long load is no hang. It waits while the engine is
// deactivated (a lost focus without bAlwaysActive), a debugger is attached or a file dialog is open (Util::PlayerWaitScope).
//
// It also logs the main thread's stack once when the game has not updated for five seconds outside a load, and how long that lasted.
// The thread runs with the reports off too: it keeps the memory history and samples the main thread for a diagnostic capture.

namespace HangWatchdog
{
	/** @brief kDataLoaded. */
	void Start();

	/**
	 * @brief Any thread: no more reports, for an error box that holds the render thread until the player closes the game. False takes one such call
	 * back: there are reports again once every caller has.
	 */
	void Ignore(bool a_ignore = true);

	/** @brief Render thread. */
	void OnPresent();

	/** @brief Main thread. */
	void OnMainUpdate();

	/** @brief Any thread: writes a hang report now, for a stall found elsewhere, with a_thread's stack first (0 for none). Waits for it. */
	void WriteReport(std::string_view a_why, std::uint32_t a_thread);
}
