#pragma once

#include "EngineFix.h"

/** @brief Moves the terrain LOD blend ring on the frame clock instead of game time, eased and leaning toward the player.
 *  Idle while terrain extends into LOD, which draws no ring. */
struct LODBlendRingFix : EngineFix
{
	std::string GetName() override { return "LOD Blend Ring Fix"; }

	Result Install() override;

	static LODBlendRingFix& GetInstance();

	/** @brief Owns the engine's ring center from this update on. Game thread, once per update after its capture (SideEffects::WriteCsEngineState). */
	void Update();

private:
	/** @brief Ends any slide, so the engine runs the per-cell LOD blend reflag it deferred. */
	void EndSlide();

	bool* blendInProgress = nullptr;
	RE::Setting* gridsToLoad = nullptr;
	float2 center;
	float2 gridCenter;
	float2 slideOrigin;
	float slideProgress = 0.0f;
	bool sliding = false;
	bool hasCenter = false;
};
