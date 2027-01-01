#pragma once

#include "RenderGraph/FrameAnchors.h"

#include <array>
#include <cstdint>
#include <string_view>

struct PhysicalSky;

/**
* @brief The cloud renderer's textures that Physical Sky's managers make or load. An empty one reads zero.
* A change of any field registers the cloud renderer again. Render thread.
*/
namespace CloudInputs
{
	// The client that makes the generated maps, ahead of cs.physical-sky.clouds.
	inline constexpr std::string_view kClientId = "cs.physical-sky.cloud-maps";

	struct Inputs
	{
		FrameAnchors::Texture shapeNoise;     // t4, 3D
		FrameAnchors::Texture profileLut;     // t11
		FrameAnchors::Texture adjustmentLut;  // t12
		FrameAnchors::Texture ndfHeight;      // t5, and the boundary raster's VS t0
		FrameAnchors::Texture ndfModeling;    // t6, and the boundary raster's VS t1
		// t101..t103: NdfManager::GetNoiseInputs()[1..3].
		std::array<FrameAnchors::Texture, 3> middleNoise;
		FrameAnchors::Texture middleWeather;   // t99, null with the layer off
		FrameAnchors::Texture cirrusWeather;   // t9, null without cirrus
		FrameAnchors::Texture cirrusPatterns;  // t10
		FrameAnchors::Texture localHeight;     // t32, array
		FrameAnchors::Texture localModeling;   // t33, array
		FrameAnchors::Texture localMaximum;    // t34, array
		FrameAnchors::Texture stormHeight;     // t55, array
		FrameAnchors::Texture stormModeling;   // t56, array
		// t60..t67 and t68..t75, arrays
		std::array<FrameAnchors::Texture, 8> voxelModeling;
		std::array<FrameAnchors::Texture, 8> voxelDistance;
		FrameAnchors::Texture voxelLighting;  // t85, array, written by the clouds client
		FrameAnchors::Texture voxelNoise;     // t76, 3D, with the voxel noise setting

		bool operator==(const Inputs&) const = default;
	};

	/** @brief The frame's inputs, after the managers updated. False, logged once, when a needed one is missing: no clouds are drawn. */
	bool Gather(const PhysicalSky& a_feature, Inputs& a_out);
}
