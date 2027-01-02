#pragma once

// Extended Materials' terrain virtual texture. DCLF draws the loaded land of each page that Extended Materials asks for, as a view set
// with a face per page that looks straight down on it, into TerrainVTPasses' land array. Land, LOD land and the objects that fade into
// the ground sample the pages through frame textures.

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Api/Feature.h"

#include <cstdint>

namespace DCLF::Integrations::ExtendedMaterials
{
	// The bake faces' ForwardPipelineKey bit. Core's are 1 and 2, first person's 4.
	inline constexpr std::uint32_t kForwardKeyTerrainBake = 8;
	/** @brief An object that does not fade into the ground: actors, loose items and meshes that opt out. */
	inline constexpr std::uint32_t kFeatureNoGroundBlend = 1u << 7;
	/** @brief Its record's bit, which Lighting.hlsl reads. A refraction draw's record has another meaning for it. */
	inline constexpr std::uint32_t kRecordNoGroundBlend = 1u << 4;

	void InstallParallaxMaterials(Api::InstallContext& a_context);
}
