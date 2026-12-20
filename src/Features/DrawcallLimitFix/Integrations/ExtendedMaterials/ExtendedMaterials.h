#pragma once

// Extended Materials' height pyramid array (t24) as a frame texture: the bounds its parallax trace reads in Lighting draws.

#include "SceneRenderer/Api/Feature.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <cstdint>

namespace DCLF::Integrations::ExtendedMaterials
{
	// t24: the height pyramid array (HeightPyramidCache::kTextureSlot).
	inline constexpr std::uint32_t kHeightPyramidsRegister = 24;

	Api::Feature Integration();
}
