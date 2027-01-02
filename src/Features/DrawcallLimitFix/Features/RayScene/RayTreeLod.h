#pragma once

// Tree LOD in the ray scene: an instance for each tree the engine shows, from the tables the tree LOD draws read, made by a GPU pass. They are
// cutouts that every ray finds (kRaySceneObjectTreeLod), placed after the object slots and the grass. Tree Wind bends their tops in the
// raster, but here they stand still. Render thread only.

#include "Features/DrawcallLimitFix/Features/RayScene/RayRegistry.h"

#include <cstdint>

namespace SceneRenderer::Api
{
	class InstallContext;
}

namespace DCLF::Features::RayScene
{
	struct TreeLodRun
	{
		std::uint32_t most = 0;         // instances, and 0 without any: then the pass records nothing
		std::uint32_t meshes = 0;       // rows
		std::uint32_t recordSlots = 0;  // of the tree LOD tables
	};

	std::uint32_t TreeLodRoom();
	/** @brief a_room: what is left after the object slots and the grass. */
	TreeLodRun PlanTreeLod(std::uint32_t a_room);
	MeshSource TreeLodMesh(std::uint32_t a_slot);

	void RegisterTreeLod(Api::InstallContext& a_context);
}
