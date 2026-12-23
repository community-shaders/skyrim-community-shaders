#pragma once

// Terrain Variation on meshes: the feature's SetupGeometry hook flags the draws of meshes that share a texture with the landscape.
// The integration keeps that in the object's record, and the shader reads the menu's Enable Mesh Support beside it, so toggling
// the setting changes no object. Terrain itself needs nothing per object.

#include "SceneRenderer/Api/Feature.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <cstdint>

namespace DCLF::Integrations::TerrainVariation
{
	// Its contributor bit in the Lighting property record: the material wraps, and its diffuse texture is a landscape texture.
	inline constexpr std::uint16_t kLandscapeTexture = 1u << 8;
	// Its feature object bit (SceneTables::featureBits): the mesh takes the variation.
	inline constexpr std::uint32_t kFeatureMeshVariation = 1u << 5;
	// Its object record flag, DCLFRecordFlags bit 3 (Lighting.hlsl, applyMeshTV).
	inline constexpr std::uint32_t kRecordMeshVariation = 1u << 3;

	Api::Feature Integration();
}
