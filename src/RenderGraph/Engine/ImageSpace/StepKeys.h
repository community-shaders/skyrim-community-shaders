#pragma once

// What identifies a step: its scope, its effect and its variant. A variant packs the choices the engine makes late (a parity, a
// level, a form, the targets of a call) into 16 bits. Each kind of step has one encoder here, which the builds that make the passes,
// the hooks that find the engine's draws and the native steps all use, so the three always agree.

#include "RenderGraph/Engine/ImageSpace/Core.h"

#include <compare>
#include <cstdint>

namespace RenderGraph::Engine::ImageSpace
{
	/** @brief Where a step is drawn: the engine scope or call whose draws it takes. Set by the scopes' hooks. */
	enum class WorldScope : std::uint8_t
	{
		None,
		Reflections,    // 100428 / 107146
		Ssao,           // RenderSSAO's first call (100520 / 107245)
		Snow,           // RenderSnowSSS (100537 / 107267), or the kMAIN copy into kSNOW_SWAP
		SsaoComposite,  // RenderSSAO's second call
		WaterBlend,
		// The world post chain's steps (ChainSteps.cpp).
		Composite,   // 99024 / 105675
		PreSlot,     // 99023 / 105674
		HdrCopy,     // when HDR is off
		Hdr,         // downsample, luminance, adaptation, bright pass and blur
		Tonemap,
		Taa,
		Screenshot,
		LdrSlot,     // after the tonemap (usesLDR)
		Upsample,
		LensFlare,   // BSLensFlare's frame function (SE 100274), before the composites
		Iblf,        // the image-based lens flares (AE 0x1414d21b0), inside the composites
		SaoCs,       // the compute SAO (100526 / 107252), from Main::Draw before the post chain
		// The start stage's water effects (StartSteps.cpp).
		WaterDisplacement,  // 31385 / 32176
		FlowCopy,           // 35561 / 36560
		UnderwaterMask,     // ISUnderwaterMask over each water shape near the camera (AE 32225, from Main::RenderWaterEffects)
		// The menu and loading screen composites (MenuSteps.cpp).
		MenuHdr,   // inside UI3DSceneManager::Render
		MenuCopy,  // ImageSpaceManager::RenderEffect with ISCopy
	};

	struct StepKey
	{
		WorldScope scope = WorldScope::None;
		Effects::ImageSpaceEffectEnum effect = Effects::ISCopy;
		std::uint16_t variant = 0;

		friend auto operator<=>(const StepKey&, const StepKey&) = default;
	};

	/** @brief The variant encoders, by the steps that use them. */
	namespace Variant
	{
		// The RenderWorld scopes (WorldSteps.cpp).

		/** @brief A step that reads the normals target of a parity: the SSR mask's downsample, the ray march over the normals. */
		constexpr std::uint16_t Parity(std::uint32_t a_parity) { return static_cast<std::uint16_t>(a_parity); }

		/** @brief The SSR ray march over the downsampled mask, which only the raster downsample (divider 2 or 3) leaves as its input. */
		inline constexpr std::uint16_t kRayMarchMask = 2;

		/**
		* @brief The water blend: the history it writes (the frame counter's parity) in bit 0, the normals parity in bit 1. The two
		* differ: the normals swap only while SSR runs (GetImageSpaceRenderTarget_TAAMASK_SSRMASK_SWAP), the history every frame.
		*/
		constexpr std::uint16_t WaterBlend(std::uint32_t a_history, std::uint32_t a_normals)
		{
			return static_cast<std::uint16_t>((a_history & 1u) | ((a_normals & 1u) << 1));
		}

		/** @brief SAO's raw AO: the normals parity in bit 0, the history it writes in bit 1. */
		constexpr std::uint16_t SaoRawAo(std::uint32_t a_normals, std::uint32_t a_history)
		{
			return static_cast<std::uint16_t>(a_normals | (a_history << 1));
		}

		/** @brief SAO's horizontal blur: the history it reads, in bit 1 as the raw AO's. */
		constexpr std::uint16_t SaoBlurH(std::uint32_t a_history) { return static_cast<std::uint16_t>(a_history << 1); }

		/** @brief The history a raw AO or horizontal blur variant names. */
		constexpr std::uint32_t SaoHistory(std::uint16_t a_variant) { return (a_variant >> 1) & 1u; }

		/**
		* @brief The SAO composite: the form in the high byte (0 SAO, 1 SAO and fog, 2 fog, 3 a copy), whether it reads the blurred
		* reflections in bit 1 and the normals parity in bit 0.
		*/
		constexpr std::uint16_t SaoComposite(std::uint32_t a_form, bool a_blurred, std::uint32_t a_normals)
		{
			return static_cast<std::uint16_t>((a_form << 8) | ((a_blurred ? 1u : 0u) << 1) | a_normals);
		}

		/** @brief The composite's copy form, with neither SAO nor fog. */
		inline constexpr std::uint16_t kSaoCompositeCopy = SaoComposite(3, false, 0);

		constexpr std::uint32_t SaoCompositeForm(std::uint16_t a_variant) { return a_variant >> 8; }
		constexpr bool SaoCompositeBlurred(std::uint16_t a_variant) { return ((a_variant >> 1) & 1u) != 0; }

		// The post chain (ChainSteps.cpp).

		/** @brief Packs a step's read and write targets (RE::RENDER_TARGET below 256). The menu composites key their calls by it. */
		constexpr std::uint16_t InOut(std::int32_t a_in, std::int32_t a_out)
		{
			return static_cast<std::uint16_t>(((a_in & 0x7f) << 8) | (a_out & 0xff));
		}

		/** @brief The read target an InOut variant names. */
		constexpr std::int32_t InOf(std::uint16_t a_variant) { return a_variant >> 8; }

		/** @brief No image-based flare step has this variant: it names target 127, which does not exist. */
		inline constexpr std::uint16_t kIblfNoStep = 0xffff;

		/**
		* @brief An image-based flare step: its t0 and output targets (RE::RENDER_TARGET below 127), and which repeat of that pair in the
		* frame it is. The blur loops draw the same pair several times, and each repeat is its own pass.
		*/
		constexpr std::uint16_t Iblf(std::int32_t a_in, std::int32_t a_out, std::uint32_t a_repeat)
		{
			return static_cast<std::uint16_t>((a_out & 0x7f) | ((a_in & 0x7f) << 7) | ((a_repeat & 3u) << 14));
		}

		/**
		* @brief A draw inside slot 6 (the full-screen blur) or 7 (get hit), by the occurrence of its shader in the slot, and whether the
		* full-screen blur's last draw blends. Bit 10 marks an inner draw, so none shares a key with a slot's own draws.
		*/
		constexpr std::uint16_t Inner(std::int32_t a_slot, Effects::ImageSpaceEffectEnum a_effect, std::uint32_t a_occurrence, bool a_blended)
		{
			const bool blends = a_slot == 6 && a_blended && a_effect == Effects::ISHDRDownSample4 && a_occurrence == 1;
			return static_cast<std::uint16_t>((blends ? 0x8000u : 0u) | (a_occurrence & 7u) << 12 | (a_slot == 7 ? 0x800u : 0u) | 0x400u);
		}

		/** @brief A luminance level. The last of a_levels levels carries a_parity, which picks the adapted target it writes. */
		constexpr std::uint16_t Luminance(std::uint32_t a_level, std::uint32_t a_levels, std::uint32_t a_parity)
		{
			return static_cast<std::uint16_t>(a_level + 1 == a_levels ? (a_level | (1u << 8) | (a_parity << 9)) : a_level);
		}

		/** @brief The bloom's bright pass: the luminance parity it reads the adapted target of. Its blur has variant 0. */
		constexpr std::uint16_t BrightPass(std::uint32_t a_parity) { return static_cast<std::uint16_t>(a_parity); }

		/** @brief The tonemap: the luminance parity in bit 15. */
		constexpr std::uint16_t Tonemap(std::uint32_t a_parity) { return static_cast<std::uint16_t>(a_parity << 15); }

		/** @brief The world TAA: the history it writes in bit 15, the normals target's parity in bit 14. */
		constexpr std::uint16_t Taa(std::uint32_t a_history, std::uint32_t a_normals)
		{
			return static_cast<std::uint16_t>((a_history << 15) | (a_normals << 14));
		}

		/** @brief The history a TAA, tonemap or menu TAA variant names in bit 15. */
		constexpr std::uint32_t HighParity(std::uint16_t a_variant) { return (a_variant >> 15) & 1u; }

		/** @brief The routed form of the tonemap (it writes the LDR scratch) and of TAA (it reads it), ChainRoute. */
		inline constexpr std::uint16_t kTonemapRouted = 1u << 14;
		inline constexpr std::uint16_t kTaaRouted = 1u << 13;

		/** @brief The compute SAO's raw AO and horizontal blur: the downscale flag in bit 0, the helper's parity in bit 1. Its vertical blur has the flag alone. */
		constexpr std::uint16_t SaoCs(std::uint32_t a_downscaled, std::uint32_t a_parity)
		{
			return static_cast<std::uint16_t>(a_downscaled | (a_parity << 1));
		}

		// The start stage's water steps (StartSteps.cpp).

		/** @brief A water displacement step: the target it writes in the high byte, its instance in the frame in the low byte. */
		constexpr std::uint16_t Displacement(std::int32_t a_target, std::uint32_t a_instance)
		{
			return static_cast<std::uint16_t>((a_target << 8) | a_instance);
		}

		constexpr std::int32_t DisplacementTarget(std::uint16_t a_variant) { return a_variant >> 8; }

		// The menu composites (MenuSteps.cpp).

		/** @brief A menu scene's tonemap or TAA UI draw: the parity in bit 15 and the call's targets (InOut). */
		constexpr std::uint16_t MenuParity(std::uint32_t a_parity, std::int32_t a_in, std::int32_t a_out)
		{
			return static_cast<std::uint16_t>((a_parity << 15) | InOut(a_in, a_out));
		}
	}
}
