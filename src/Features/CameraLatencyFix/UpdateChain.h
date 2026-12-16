#pragma once

#include "Features/CameraLatencyFix/InputTap.h"
#include "Features/CameraLatencyFix/LookHooks.h"

#include <cstdint>
#include <vector>

/**
* @brief Camera Latency Fix's game-thread part: the early input poll and CS's look application.
*
* The engine polls input in the serving thread's "Poll controls" frame job (SE 35575, AE 36578), after Main::UpdatePlayer, so a poll
* feeds the next update. The early poll runs it at the start of PlayerCharacter::Update on the main thread instead, and the job skips
* its poll for that update: one poll an update, as before, one update sooner. Paused or frozen updates poll inline in Main::Update and
* start no frame jobs, so the early poll leaves them alone.
*
* With late look on, the early poll always runs (the setting aside) and LateLook::Apply turns the camera by the poll's look input right
* after it, before the player's update: the poll's look vector must not reach any of the game's consumers once Apply cleared it.
*/
namespace CameraLatency::UpdateChain
{
	/** @brief Hooks PlayerCharacter::Update and the poll job. At load. */
	void Install();

	/** @brief Whether Install ran: PlayerCharacter::Update polls input on a main-only pass of the simulation lane. Any thread. */
	bool Installed();

	/**
	* @brief Main thread, right after the simulation lane's Main::UpdatePlayer. Polls the input when no frame job does and
	* PlayerCharacter::Update did not run: in the free camera (tfc) Main::UpdatePlayer calls another function in its place, and it calls
	* none while the player has no 3D. The camera's update comes later in the pass, so the free camera moves by this poll.
	*/
	void PollIfPlayerDidNot(float a_delta);

	/** @brief Counters for the Debug section. Any thread. */
	struct ChainStats
	{
		std::uint64_t earlyPolls = 0;     // polls at PlayerCharacter::Update's start
		std::uint64_t jobSkips = 0;       // Poll controls jobs that skipped their poll after an early one
		std::uint64_t jobPolls = 0;       // Poll controls jobs that polled
		std::uint64_t playerUpdates = 0;  // PlayerCharacter::Update calls that reached CS's hook
		std::uint64_t lanePolls = 0;      // polls after Main::UpdatePlayer, where PlayerCharacter::Update did not run
	};
	ChainStats GetStats();

	/** @brief The early poll's hooks, for LookHooks. Any thread, after Install. */
	std::vector<LookHooks::OwnHook> OwnHooks();
}
