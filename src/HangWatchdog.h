#pragma once

// The render thread's watchdog. Every Present beats it. A thread of its own checks once a second, and when the render thread has not
// presented for CS_HANG_WATCHDOG seconds (15 by default, 0 turns it off) it asks the crash dump helper (CrashDump.h) for every
// thread's stack, the render thread's first, as text, plus a minidump. Both go beside the log as CommunityShaders-Hang-<time>.txt
// and .dmp.
//
// Shader compiles and loading progress (cells attaching) count as beats, so a cold shader cache does not trip it. A loading screen
// that neither presents nor makes progress still does. In a test run a hang ends the run with the outcome hang (src/Testing).
//
// A game that stops rendering because it lost focus is not a hang: while the engine is deactivated (a tab-out without bAlwaysActive)
// the watchdog waits, and a stall counts from when it is active again. It also waits while a debugger is attached. One report is
// written per stall, at most three a session; a stall that ends is logged with its length.

namespace HangWatchdog
{
	/** @brief kDataLoaded: starts the watchdog thread. It watches from the next Present on. */
	void Start();

	/** @brief Any thread: no more reports, for an error box that holds the render thread until the player closes the game. */
	void Ignore();

	/** @brief Render thread, every Present: the beat. */
	void OnPresent();

	/**
	 * @brief Any thread: writes a hang report now, for a stall found elsewhere (a lane that stopped while frames go on). Logs a_why and
	 * the render graph's state, then asks the helper for every thread's stack, a_thread's first (0 for none), and a minidump. Returns
	 * once they are written or the helper gave up.
	 */
	void WriteReport(std::string_view a_why, std::uint32_t a_thread);
}
