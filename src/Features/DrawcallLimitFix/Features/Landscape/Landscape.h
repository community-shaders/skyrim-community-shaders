#pragma once

// Terrain: the MTLand and MTLandLODBlend Lighting techniques (8, 19). LOD terrain belongs to Features/Lod.

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Api/Feature.h"

#include <cstdint>

namespace DCLF::Features::Landscape
{
	// A frame binding. LandscapeSeams.hlsli's DCLFSeamQuads declares the same register.
	inline constexpr std::uint32_t kSeamQuadsRegister = 39;

	Api::Feature Feature();
	void InstallSeams(Api::InstallContext& a_context);
}
