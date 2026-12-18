#pragma once

// Tree Wind for DynDOLOD's object LOD tree shapes that DCLF draws (TreeLodWind.cpp). Community Shaders' Tree Wind sways these shapes
// in the engine's draws through its SetupGeometry hooks, which DCLF's draws never reach. DCLF classifies them when it captures them,
// builds their bend data on a background lane, and its Lighting vertex stages read it, with the frame's wind, from one buffer at t99.
// This header is light, so the LOD feature's capture can call in.

#include "SceneRenderer/Api/EntryRanges.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <cstdint>
#include <memory>

namespace DCLF::Features::TreeWind
{
	/** @brief t99: the tree LOD wind buffer (Lighting.hlsl, DCLFTreeLodWind), one uint4 a row. */
	inline constexpr std::uint32_t kLodWindRegister = 99;
	/** @brief Rows 0-4 hold the frame's TreeWindCB (::TreeWind::WindCB). The shapes' bend data starts after them. */
	inline constexpr std::uint32_t kLodWindRows = 5;
	/** @brief The object record word that names a shape's first row (DCLFTreeParams.z). 0 for every other object. */
	inline constexpr std::uint32_t kLodRecordWord = 6;

	/**
	 * @brief A copy of an object LOD sub-index shape's positions and indices when Tree Wind sways it, else null.
	 * For the shape's record, so it is called on the capturing thread, while the capture holds the shape.
	 */
	std::shared_ptr<const Api::GeometryCopy> CopyLodShape(const void* a_geometry);
}
