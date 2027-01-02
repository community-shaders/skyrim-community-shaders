#pragma once

// What picks one of an effect's steps in a scope, and the end-of-frame effects' slots. No engine types.

#include <compare>
#include <cstdint>

namespace RenderGraph::Engine::ImageSpace
{
	/**
	* @brief The end-of-frame effects by their place in ImageSpaceManager::effects, which is their draw order and their bit in the slot masks. From
	* kDepthOfField on they draw after the tonemap when the frame uses the LDR target.
	*/
	namespace Slot
	{
		inline constexpr std::uint32_t kWorldMap = 0;
		inline constexpr std::uint32_t kRefraction = 1;
		inline constexpr std::uint32_t kFxaa = 2;
		inline constexpr std::uint32_t kDepthOfField = 3;
		inline constexpr std::uint32_t kUnused = 4;  // no effect in the engine
		inline constexpr std::uint32_t kRadialBlur = 5;
		inline constexpr std::uint32_t kFullScreenBlur = 6;
		inline constexpr std::uint32_t kGetHit = 7;
		inline constexpr std::uint32_t kCount = 8;

		// Two rows of blur effects, one entry a radius. The full-screen blur and get hit draw with the first.
		inline constexpr std::uint32_t kFirstBlur = 9;
		inline constexpr std::uint32_t kFirstBloomBlur = 0x17;
		inline constexpr std::uint32_t kHdr = 0x1e;  // adaptation and the tonemap

		constexpr bool AfterTonemap(std::uint32_t a_slot) { return a_slot >= kDepthOfField && a_slot < kCount; }
	}

	/**
	* @brief The choices between the steps of one effect in one scope. The builds, the hooks and the native steps set the same fields, and only
	* those the effect has a choice in.
	*/
	struct StepVariant
	{
		/** @brief The history the step writes, or of a reader the frame's parity whose target it reads. */
		std::uint32_t parity = 0;
		/** @brief The normals target's parity. It swaps only while SSR runs and by snapshot, the histories every render. */
		std::uint32_t normals = 0;
		/** @brief A mip or luminance level, a lens flare channel, or which of an effect's draws in the scope it is. */
		std::uint32_t index = 0;
		/** @brief The SAO composite's: 0 SAO, 1 SAO and fog, 2 fog. */
		std::uint32_t form = 0;
		/** @brief Slot::kFullScreenBlur or kGetHit for a draw inside those effects, which share shaders with each other. */
		std::uint32_t slot = 0;
		/** @brief The targets a menu's call names. */
		std::int32_t in = 0, out = 0;
		/** @brief The last luminance level, which alone has a parity: that of the adapted target it writes. */
		bool last = false;
		/** @brief The ray march over the downsampled mask, which only the raster downsample (divider 2 or 3) leaves. */
		bool masked = false;
		/** @brief The SAO composite that reads the blurred reflections. */
		bool blurred = false;
		/** @brief The full-screen blur's upsample that blends. */
		bool blended = false;
		/** @brief ChainRoute's form: the tonemap writes the LDR scratch, and TAA or the depth of field reads it. */
		bool routed = false;
		/** @brief The tonemap that reads the scene Post Processing's chain left in ChainSteps::posted. */
		bool posted = false;
		/** @brief Refraction from kMAIN straight into the display colour (ChainKey::refractionDirect). */
		bool direct = false;

		friend auto operator<=>(const StepVariant&, const StepVariant&) = default;
	};
}
