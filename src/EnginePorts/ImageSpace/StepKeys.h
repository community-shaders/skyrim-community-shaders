#pragma once

// What identifies a step.

#include "EnginePorts/ImageSpace/Core.h"
#include "EnginePorts/ImageSpace/StepVariants.h"

#include <compare>
#include <cstdint>
#include <string>

namespace RenderGraph::Engine::ImageSpace
{
	/** @brief The engine scope or call whose draws a step takes, set by the hooks. */
	enum class WorldScope : std::uint8_t
	{
		None,
		Reflections,    // 100428 / 107146
		Ssao,           // RenderSSAO's first call (100520 / 107245)
		Snow,           // the kMAIN copy into kSNOW_SWAP, which the composite reads
		SsaoComposite,  // RenderSSAO's second call
		WaterBlend,
		// The world post chain's steps (ChainSteps.cpp).
		Composite,  // 99024 / 105675
		PreSlot,    // 99023 / 105674
		HdrCopy,    // when HDR is off
		Hdr,        // downsample, luminance, adaptation, bright pass and blur
		Tonemap,
		Taa,
		Screenshot,
		LdrSlot,    // after the tonemap (usesLDR)
		LensFlare,  // BSLensFlare's frame function (SE 100274), before the composites
		// The pre-depth stage's water effects (StartSteps.cpp).
		WaterDisplacement,  // 31385 / 32176
		UnderwaterMask,     // ISUnderwaterMask over each water shape near the camera (AE 32225, from Main::RenderWaterEffects)
		// The menu and loading screen composites (MenuSteps.cpp).
		MenuHdr,   // inside UI3DSceneManager::Render
		MenuCopy,  // ImageSpaceManager::RenderEffect with ISCopy
	};

	struct StepKey
	{
		WorldScope scope = WorldScope::None;
		Effects::ImageSpaceEffectEnum effect = Effects::ISCopy;
		StepVariant variant{};

		friend auto operator<=>(const StepKey&, const StepKey&) = default;
	};

	/** @brief For messages, after an effect's name: " (index 2, routed 1)", with the fields that are set. Empty when none is. */
	std::string VariantText(const StepVariant& a_variant);
}
