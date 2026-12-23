#pragma once

// Terrain Helper: the height maps it keeps beside a landscape material, which its SetupMaterial hook binds at t92-t97 with a bit per
// layer in the permutation. The integration reads them when the material is captured and puts both into the material's row, so the
// land and the terrain virtual texture's bakes, which draw from the same rows, have them.

#include "SceneRenderer/Api/Feature.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <array>
#include <cstdint>

namespace DCLF::Integrations::TerrainHelper
{
	// t92-t97: a landscape layer's height map each, the contributor's registers in static storage.
	inline constexpr std::array<std::uint32_t, 6> kTextureRegisters{ 92, 93, 94, 95, 96, 97 };
	// The material row's feature flags, with the values of Permutation::ExtraFeatureFlags' THLand0HasDisplacement (layer 0, the others
	// after it) and THLandHasDisplacement.
	inline constexpr std::uint32_t kFirstLayerFlag = 1u << 0;
	inline constexpr std::uint32_t kAnyLayerFlag = 1u << 9;

	Api::Feature Integration();
}
