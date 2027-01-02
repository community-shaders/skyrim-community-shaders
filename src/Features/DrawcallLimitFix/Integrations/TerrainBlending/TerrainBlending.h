#pragma once

// Terrain Blending holds the terrain back while it is on. It draws it after the opaque pass, blended over what lies beneath, then the
// meshes that opt out (kNoTransparencyMultiSample) with an EQUAL test.

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Api/Feature.h"

#include <cstdint>

namespace DCLF::Integrations::TerrainBlending
{
	// The held groups' slots.
	inline constexpr Api::MainRangeSlot kTerrainRange = Api::MainRangeSlot::Appended0;
	inline constexpr Api::MainRangeSlot kNoBlendRange = Api::MainRangeSlot::Appended1;
}
