#pragma once

// Landscape: DCLF draws terrain, the MTLand and MTLandLODBlend Lighting techniques (8, 19).
// Core owns the shared land material handling. LOD terrain belongs to Features/Lod.

#include "SceneRenderer/Api/Feature.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <cstdint>

namespace DCLF::Features::Landscape
{
	// The seams quad table, a frame binding. LandscapeSeams.hlsli's DCLFSeamQuads declares the same register.
	inline constexpr std::uint32_t kSeamQuadsRegister = 39;

	Api::Feature Feature();
	/** @brief Registers per-quad landscape seam resources for the batched terrain shaders. */
	void InstallSeams(Api::InstallContext& a_context);
}
