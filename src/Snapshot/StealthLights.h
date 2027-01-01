#pragma once

/**
 * @brief The stealth light level of NPCs, on the game thread and its jobs. AIProcess::CalculateLightValue (SE 38900, AE 39946) sums the light list of the
 * NPC's skin, which the engine fills only for geometry its own render half accumulated. So CS sums the world's active lights whose radius reaches the skin.
 * The player's sum is the engine's own: it walks the world ShadowSceneNode's lists, which ProcessQueuedLights keeps current in each world update.
 */
namespace Snapshot::StealthLights
{
	void InstallHooks();
}
