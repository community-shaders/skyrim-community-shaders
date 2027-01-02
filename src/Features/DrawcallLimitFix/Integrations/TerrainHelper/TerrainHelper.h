#pragma once

// The height maps that Terrain Helper keeps beside a landscape material. Its SetupMaterial hook binds them at t92-t97 with a bit per layer
// in the permutation. Here both go into the material's row, which the terrain virtual texture's bakes draw from too.

#include <array>
#include <cstdint>

namespace DCLF::Integrations::TerrainHelper
{
	// A landscape layer's height map each. In static storage, as the contributor needs.
	inline constexpr std::array<std::uint32_t, 6> kTextureRegisters{ 92, 93, 94, 95, 96, 97 };
	// The material row's feature flags, with the values of Permutation::ExtraFeatureFlags' THLand0HasDisplacement (layer 0, the others
	// after it) and THLandHasDisplacement.
	inline constexpr std::uint32_t kFirstLayerFlag = 1u << 0;
	inline constexpr std::uint32_t kAnyLayerFlag = 1u << 9;
}
