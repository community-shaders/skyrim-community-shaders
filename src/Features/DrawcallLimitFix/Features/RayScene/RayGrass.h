#pragma once

// Grass in the ray scene, off by default (CS_DCLF_RAY_SCENE_GRASS): an instance for each blade cluster near the eye, picked by a GPU pass,
// nearest first. The instances come after the object slots, and each names a row its bucket shares (RaySceneHit::Object). The wind, Grass
// Collision and the thinning with distance are left out. Render thread only.

#include "Features/DrawcallLimitFix/Features/RayScene/RayRegistry.h"

#include <array>
#include <cstdint>

namespace SceneRenderer::Api
{
	class InstallContext;
}

namespace DCLF::Features::RayScene
{
	/** @brief Rings of equal width around the eye that the pass counts, to keep the nearest where there are too many. */
	inline constexpr std::uint32_t kGrassRings = 64;

	struct GrassRun
	{
		std::uint32_t most = 0;           // instances. 0: none, and the pass records nothing.
		std::uint32_t instanceSlots = 0;  // of the grass tables
		std::uint32_t buckets = 0;        // rows, after the object slots'
		float radius = 0.0f;
		std::array<float, 3> eye{};
		float complexThreshold = 0.0f;  // Grass Lighting's
	};

	/** @brief 0 without grass. In world units. */
	float GrassRadius();
	std::uint32_t MostGrass();

	/** @brief a_room: what is left after the object slots. */
	GrassRun PlanGrass(std::uint32_t a_room);
	MeshSource GrassMesh(std::uint32_t a_slot);

	void RegisterGrass(Api::InstallContext& a_context);
}
