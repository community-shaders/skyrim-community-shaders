#pragma once

// The game's tree LOD in the ray scene: the crossed planes that stand in for the trees of cells that are not loaded. A structure per mesh,
// and an instance for each tree that the engine shows, from the tables the tree LOD draws read. A pass of the GPU makes them each frame.
//
// They are cutouts that every ray finds (kRaySceneObjectTreeLod). Their instances and rows come after the object slots' and the grass's.
// Tree Wind bends their tops in the raster. Here they stand still. Render thread only.

#include "Features/DrawcallLimitFix/Features/RayScene/RayMeshSet.h"

#include <cstdint>

namespace SceneRenderer::Api
{
	class InstallContext;
}

namespace DCLF::Features::RayScene
{
	inline constexpr std::uint32_t kMaxTreeLodMeshes = 256;

	/** @brief What a run does with tree LOD. */
	struct TreeLodRun
	{
		std::uint32_t most = 0;         // instances, and 0 without any: then the pass records nothing
		std::uint32_t meshes = 0;       // rows
		std::uint32_t recordSlots = 0;  // of the tree LOD tables
	};

	/** @brief The instances and rows tree LOD needs now. */
	std::uint32_t TreeLodRoom();
	/** @brief The structures of a_meshes, and the run's instances and rows. a_room: what is left after the object slots and the grass. */
	void PlanTreeLod(MeshSet& a_meshes, const MeshSet::Planning& a_planning, std::uint32_t a_room);

	/** @brief Install. The pass. */
	void RegisterTreeLod(Api::InstallContext& a_context);
}
