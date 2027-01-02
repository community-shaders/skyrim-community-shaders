#pragma once

#include "Features/CameraLatencyFix/LookHooks.h"

#include <vector>

/**
* @brief The early input poll. The engine polls in the serving thread's "Poll controls" frame job, after Main::UpdatePlayer, so a poll feeds the
* next update. The early poll runs at the start of PlayerCharacter::Update on the main thread instead, and the job skips its own. Paused
* or frozen updates poll inline in Main::Update and start no frame jobs, so they are left alone. For a pass of the simulation lane without a
* Poll controls job, the lane polls before Main::UpdatePlayer (LaneSites.cpp).
*
* LateLook::Apply runs right after the poll and before the player's update, so none of the game's consumers see the look vector it clears.
*/
namespace CameraLatency::UpdateChain
{
	/** @brief False, with a log line, when another plugin patched the poll job's jump: CS's hook would drop the plugin's. */
	bool SiteIsEngines();

	/** @brief At load, only when SiteIsEngines. */
	void Install();

	/** @brief For LookHooks. Any thread, after Install. */
	std::vector<LookHooks::OwnHook> OwnHooks();
}
