#pragma once

// Tree Wind for DynDOLOD's object LOD tree shapes that DCLF draws (TreeLodWind.cpp). Community Shaders' Tree Wind sways these shapes
// in the engine's draws through its SetupGeometry hooks, which DCLF's draws never reach. DCLF classifies them when it captures them,
// builds their bend data on a background lane, and its Lighting vertex stages read it, with the frame's wind, from one buffer at t99.
// This header is light, so the LOD feature's capture can call in.

#include <cstdint>

namespace DCLF::Features::TreeWind
{
	/** @brief t99: the tree LOD wind buffer (Lighting.hlsl, DCLFTreeLodWind), one uint4 a row. */
	inline constexpr std::uint32_t kLodWindRegister = 99;
	/** @brief Rows 0-4 hold the frame's TreeWindCB (::TreeWind::WindCB). The shapes' blocks start after them. */
	inline constexpr std::uint32_t kLodWindRows = 5;
	/** @brief The object record word that names a shape's header row (DCLFTreeParams.z). 0 for every other object. */
	inline constexpr std::uint32_t kLodRecordWord = 6;

	/**
	 * @brief Copies an object LOD sub-index shape's positions and indices when Tree Wind classifies it as a tree shape.
	 * Called by every capture of a sub-index shape (the LOD feature's ranges capture), on the capturing thread, while the capture holds
	 * the shape. A shape already copied with the same vertex buffer is not copied again.
	 */
	void CaptureLodShape(const void* a_geometry);
}
