#pragma once

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"

#include <cstdint>

namespace DCLF::Features::Shadows::Engine::Address
{
	// The shadow lights' selection.
	inline constexpr SceneRenderer::Engine::Offset kCalculateAndDrawShadowCasterLights{ { 107132 }, { 100414 } };  // NiCamera::CalculateAndDrawShadowCasterLights
	inline constexpr SceneRenderer::Engine::Offset kCastersCallSite{ { 36559, 0x1c4 }, { 35560, 0x1c4 } };         // Main::Draw's call of it (Main::Draw +0x1C4)
	// What the shadow lights' Render and RenderShadowmap (AE 107604, SE 100820) read and write besides the light.
	inline constexpr SceneRenderer::Engine::Offset kShadowFreeMask{ { 391715 }, { 513748 } };   // std::uint32_t: the free slices of kSHADOWMAPS
	inline constexpr SceneRenderer::Engine::Offset kVolumetricCopy{ { 391108 }, { 513334 } };   // std::uint32_t: 2 when the cascades take a volumetric copy
	inline constexpr SceneRenderer::Engine::Offset kFocusTargetBase{ { 255253 }, { 305513 } };  // std::uint32_t: the focus views' first slice in kSHADOWMAPS
}
