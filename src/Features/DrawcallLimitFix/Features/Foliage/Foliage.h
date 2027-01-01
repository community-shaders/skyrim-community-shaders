#pragma once

// The main view's trees lit from the IDs the Z-prepass writes (SceneRenderer/Gpu/Pipelines/FoliageVisibility.h): the screen's foliage pixels
// are sorted into lists of one bucket, pipeline row and material row each, the vertices they need are posed once, and compute lights the lists.

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Api/Feature.h"

namespace DCLF::Features::Foliage
{
	/** @brief The lighting's samplers with the frame's mip bias (Common/DCLFObjects.hlsli, FoliageSamplers). */
	inline constexpr std::uint32_t kSamplersRegister = 44;

	Api::Feature Feature();

	void RegisterPasses(Api::InstallContext& a_context);
}
