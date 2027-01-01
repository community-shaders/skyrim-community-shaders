#pragma once

// What only the main view's draws use. Core keeps what every view shares.

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Api/Feature.h"

#include <cstdint>

namespace DCLF::Features::MainView
{
	// t17: the main view's scene depth, which the game or Terrain Blending owns.
	inline constexpr std::uint32_t kSceneDepthRegister = 17;

	Api::Feature Feature();

	void RegisterPasses(Api::InstallContext& a_context);
}
