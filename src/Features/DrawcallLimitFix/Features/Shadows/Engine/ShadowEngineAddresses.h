#pragma once

// Engine addresses only Shadows/Engine reads. Shared ones stay in Core/Engine/EngineAccess.h. Included by the feature's sources only.

#include "Features/DrawcallLimitFix/Core/Engine/EngineAccess.h"

#include <cstdint>

namespace DCLF::Features::Shadows::Engine::Address
{
	// The shadow lights' selection.
	inline constexpr DCLF::Engine::Offset kCalculateAndDrawShadowCasterLights{ { 107132 }, { 100414 } };  // NiCamera::CalculateAndDrawShadowCasterLights
	inline constexpr DCLF::Engine::Offset kCastersCallSite{ { 36559, 0x1c4 }, { 35560, 0x1c4 } };                      // Main::Draw's call of it (Main::Draw +0x1C4)
	// What the shadow lights' Render (BSShadowDirectionalLight, BSShadowFrustumLight, BSShadowParabolicLight) and RenderShadowmap
	// (AE 0x1414f0cf0, SE 0x141305610) read and write besides the light, for the native shadow maps.
	inline constexpr DCLF::Engine::Offset kShadowFreeMask{ { 391715 }, { 513748 } };       // std::uint32_t: the free slices of kSHADOWMAPS
	inline constexpr DCLF::Engine::Offset kVolumetricCopy{ { 391108 }, { 513334 } };       // std::uint32_t: 2 when the cascades take a volumetric copy
	inline constexpr DCLF::Engine::Offset kFocusTargetBase{ { 255253 }, { 305513 } };      // std::uint32_t: the focus views' first slice in kSHADOWMAPS
	inline constexpr DCLF::Engine::Offset kCurrentAccumulator{ { 414600 }, { 527650 } };   // BSShaderAccumulator*: SubmitAccumulator's accumulator
	inline constexpr DCLF::Engine::Offset kGraphicsState{ { 411479 }, { 524998 } };        // BSGraphics::State, the object
	inline constexpr DCLF::Engine::Offset kSetCameraVectors{ { 77504 }, { 75695 } };       // State::SetCameraData(eye, dir, up, right, frustum, viewport)
}
