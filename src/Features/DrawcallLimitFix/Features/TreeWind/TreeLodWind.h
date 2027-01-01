#pragma once

// Tree Wind for DynDOLOD's object LOD tree shapes that DCLF draws. In the engine's draws its SetupGeometry hooks sway them, which DCLF's draws
// never reach. So DCLF builds their bend data on a background lane, and its Lighting vertex stages read it with the frame's wind at t99. The LOD
// feature's capture includes this header, so it stays light.

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Api/EntryRanges.h"

#include <cstdint>
#include <memory>

namespace DCLF::Features::TreeWind
{
	/** @brief One uint4 a row (Lighting.hlsl, DCLFTreeLodWind). */
	inline constexpr std::uint32_t kLodWindRegister = 99;
	/** @brief Rows 0-4 hold the frame's ::TreeWind::WindCB. The bend data starts after them. */
	inline constexpr std::uint32_t kLodWindRows = 5;
	/** @brief The object record word that names a shape's first row (DCLFTreeParams.z), or 0. */
	inline constexpr std::uint32_t kLodRecordWord = 6;

	/** @brief An object LOD shape's positions and indices when Tree Wind sways it, else null. On the thread that captures the shape and holds it. */
	std::shared_ptr<const Api::GeometryCopy> CopyLodShape(const void* a_geometry);
}
