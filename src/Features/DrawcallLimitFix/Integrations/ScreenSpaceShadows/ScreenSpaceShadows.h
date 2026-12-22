#pragma once

// Screen Space Shadows' shadow texture (t45) and local contact shadows (t21) as frame textures, for its graph path only.
// The colour commits keep the captured view, and on the ORG path read the published texture instead.

#include "SceneRenderer/Api/Feature.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <cstdint>

namespace DCLF::Integrations::ScreenSpaceShadows
{
	// t45: the shadow texture.
	inline constexpr std::uint32_t kShadowTextureRegister = 45;

	// The contact shadows of Light Limit Fix's lights. The D3D11 draws read them at t46, where the graph water has its refraction.
	inline constexpr std::uint32_t kLocalContactRegister = 21;

	Api::Feature Integration();
}
