#pragma once

// Extended Materials' terrain virtual texture in Drawcall Limit Fix's draws. DCLF draws the loaded land of each page Extended Materials
// asks for, as a view set of its own: a face per page, looking straight down on the page's rectangle, into ORGTerrainVT's land array.
// Its land, LOD land and the objects that fade into the ground then sample the pages through six frame textures.

#include "SceneRenderer/Api/Feature.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <cstdint>

namespace DCLF::Integrations::ExtendedMaterials
{
	// The terrain virtual texture's registers (ExtendedMaterialsTerrainVT.hlsli, ExtendedMaterialsLodTerrain.hlsli).
	inline constexpr std::uint32_t kPageTableRegister = 23;
	inline constexpr std::uint32_t kLodDataRegister = 27;
	inline constexpr std::uint32_t kPoolRegister = 32;
	inline constexpr std::uint32_t kAlbedoRegister = 57;
	inline constexpr std::uint32_t kHeightRegister = 68;
	inline constexpr std::uint32_t kLodConstantsRegister = 33;
	// The bake faces' ForwardPipelineKey bit. Core's are 1 and 2, first person's 4.
	inline constexpr std::uint32_t kForwardKeyTerrainBake = 8;
	/** @brief The feature bit of an object that does not fade into the ground: actors, loose items and meshes that opt out. */
	inline constexpr std::uint32_t kFeatureNoGroundBlend = 1u << 7;
	/** @brief Its record's bit, which Lighting.hlsl reads. A refraction draw's record has another meaning for it. */
	inline constexpr std::uint32_t kRecordNoGroundBlend = 1u << 4;

	/** @brief Registers the material contributor of multilayer parallax under a projected material (ProjectedMultilayer.cpp). */
	void InstallProjectedMultilayer(Api::InstallContext& a_context);

	Api::Feature Integration();
}
