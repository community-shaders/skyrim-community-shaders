#pragma once

#include "Features/CameraLatencyFix/InputTap.h"

#include <cstdint>

/**
* @brief Camera Latency Fix's game-thread part: the early input poll and the look latch (rel-enginelat.md).
*
* The engine polls input in the serving thread's "Poll controls" frame job (SE 35575, AE 36578), after Main::UpdatePlayer, so a poll
* feeds the next update. The early poll runs it at the start of PlayerCharacter::Update on the main thread instead, and the job skips
* its poll for that update: one poll an update, as before, one update sooner. Paused or frozen updates poll inline in Main::Update and
* start no frame jobs, so the early poll leaves them alone.
*
* The latch: the player's movement agent turns a poll's look vector into heading after the update has built its camera, so an
* update's camera holds the look input of the polls up to the one the previous update read. A free-rotation camera reads the look
* vector itself in this update's camera step, so it holds this update's poll. The latch records the tap's consumed counts at each of
* those polls.
*/
namespace CameraLatency::UpdateChain
{
	/** @brief Hooks PlayerCharacter::Update and the poll job. With a_native, also the movement agent (the heading's gain). At load. */
	void Install(bool a_native);

	/** @brief Whether Install ran: PlayerCharacter::Update polls input on a main-only pass of the simulation lane. Any thread. */
	bool Installed();

	/** @brief What an update's camera holds. */
	struct LookLatch
	{
		InputTap::TapCounts heading;  // through the poll the previous update read: the heading and first person
		// Third person's chased camera: through the poll of the last earlier update that was not a simulation lane main-only pass.
		// Measured at lane 20 and cap 30: a main-only pass's poll shows in the third-person camera one update later than in first
		// person (the turn lands two polls at once at the next pass), so after such a pass the camera holds one poll less.
		InputTap::TapCounts headingThird;
		InputTap::TapCounts free;     // through this update's poll: third person's free rotation, and pitch
		float rotationScale = 0.0f;   // the movement agent's heading speed for a look vector of 1 (radians a second), 0 before it ran
		bool valid = false;           // PlayerCharacter::Update ran in this update and the one before
	};

	/** @brief The update's latch. Game thread, once a capture. */
	LookLatch Take();

	/** @brief Counters for the Debug section. Any thread. */
	struct ChainStats
	{
		std::uint64_t earlyPolls = 0;  // polls at PlayerCharacter::Update's start
		std::uint64_t jobSkips = 0;    // Poll controls jobs that skipped their poll after an early one
		std::uint64_t jobPolls = 0;    // Poll controls jobs that polled
	};
	ChainStats GetStats();
}
