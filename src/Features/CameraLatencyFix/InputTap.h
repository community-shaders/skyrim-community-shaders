#pragma once

#include "Features/CameraLatencyFix/LookHooks.h"

#include <cstdint>
#include <vector>

/**
* @brief Camera Latency Fix's input tap (native only): the game's mouse read, served from the input thread (Input/InputThread.h).
*
* The engine reads the mouse with DirectInput in immediate mode at its poll (BSWin32MouseDevice::Poll's GetDeviceState call, SE 67491
* +0x5F, AE 68802 +0x74, GOG +0x5F: its build has no Steam overlay check before the read). The tap replaces that call: the game gets the input thread's counts since its last read, the wheel in z
* and the newest buttons, with no device call, so the game never acquires the mouse and never takes the thread's Raw Input
* registration. The render side reads the same totals without locks.
*
* Totals are in mouse counts. "Consumed" is what the game's polls took. Counts a poll read but did not apply to look (a menu or CS's
* UI took them) are dropped: they leave both totals, so the render side never turns by them. Test counts (the "look" command) and the gamepad's look,
* turned into the counts that would give the same turn, are consumed at the poll that applies them. Between polls the render side
* adds the gamepad's turn: the stick's time-integral since the last poll times the gain the game showed at that poll. The next poll
* consumes that same turn, so the drawn camera never steps back.
*/
namespace CameraLatency::InputTap
{
	/** @brief Mouse counts, x right and y down, as the device reports them. */
	struct TapCounts
	{
		double x = 0.0, y = 0.0;

		bool operator==(const TapCounts&) const = default;
	};

	/**
	* @brief Starts the input thread and detours the mouse poll's device read. Native only, at load. Fatal if the call site's bytes are
	* not the engine's.
	*/
	void Install();

	/** @brief Whether Install ran. Any thread. */
	bool Installed();

	/** @brief What the game's polls consumed so far. Any thread. */
	TapCounts Consumed();

	/**
	* @brief Render side: every count so far, the game's unread ones included, plus the gamepad's turn since the game's last poll.
	* Any thread; never blocks.
	*/
	TapCounts Read();

	/** @brief Whether the game's last mouse read gave it any counts. Game poll, after the read. */
	bool LastReadMoved();

	/** @brief The game's poll did not apply its last read's counts to look: they leave the totals. Game poll, after the dispatch. */
	void DropLastRead();

	/** @brief The game's poll applied a_counts that came from no device (test counts): they count as read and consumed. Game poll. */
	void ConsumeVirtual(TapCounts a_counts);

	/**
	* @brief The game's poll applied the gamepad's look as a_counts over a_seconds (zero counts when the stick gave none). Consumes the
	* turn the render side extrapolated since the previous poll, or a_counts when it had no gain; a_counts a second over the stick's
	* position become the gain it turns by until the next poll. Game poll.
	*/
	void ConsumePad(TapCounts a_counts, double a_seconds);

	/** @brief Counters for the Debug section. */
	struct TapStats
	{
		std::uint64_t gameReads = 0;    // the game's reads of the mouse, served from the input thread
		std::uint64_t renderReads = 0;  // the render side's reads
		std::uint64_t padPolls = 0;     // game polls that set a gamepad gain
	};

	/** @brief The counters so far. Any thread. */
	TapStats GetStats();

	/** @brief The mouse read's hook, for LookHooks. Empty before Install. Any thread. */
	std::vector<LookHooks::OwnHook> OwnHooks();
}
