#pragma once

// Terrain Variation on meshes that share a texture with the landscape. The shader reads the menu's Enable Mesh Support beside the record's
// flag, so toggling the setting changes no object. Terrain itself needs nothing per object.

#include <cstdint>

namespace DCLF::Integrations::TerrainVariation
{
	// The Lighting property record's bit: the material wraps, and its diffuse texture is a landscape texture.
	inline constexpr std::uint16_t kLandscapeTexture = 1u << 8;
	inline constexpr std::uint32_t kFeatureMeshVariation = 1u << 5;
	// DCLFRecordFlags' bit (Lighting.hlsl, applyMeshTV).
	inline constexpr std::uint32_t kRecordMeshVariation = 1u << 3;
}
