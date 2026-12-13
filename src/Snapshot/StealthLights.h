#pragma once

#include <cstdint>
#include <string>

/**
* @brief The stealth light level's light membership, from game data on the game thread (graph modes).
*
* AIProcess::CalculateLightValue (SE 38900, AE 39946) sums lights the render half maintains: the world ShadowSceneNode's
* active lists for the player (ShadowSceneNode::ProcessQueuedLights applies the add and remove queues), and the skin
* property's light list for an NPC (the render half's light attach walk). In the graph modes CS answers both sums from a membership
* it rebuilds at the call: the active lists with the queues applied, and for an NPC the lights whose radius reaches its skin.
* The engine's lists are left alone; the renderer still uses them.
*/
namespace Snapshot::StealthLights
{
	/** @brief Graph modes: redirects the light level's sums. Called by SideEffects::InstallHooks. */
	void InstallHooks();

	/** @brief The counters since the last call, for the side effects line, or empty outside the graph modes. */
	std::string TakeStatsLine();
}
