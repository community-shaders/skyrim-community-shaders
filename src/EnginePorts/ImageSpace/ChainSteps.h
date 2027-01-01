#pragma once

#include "EnginePorts/ImageSpace/Core.h"
#include "EnginePorts/ImageSpace/PostChain.h"
#include "EnginePorts/ImageSpace/Steps.h"
#include "EnginePorts/ImageSpace/WorldSteps.h"
#include "RenderGraph/Frame/Variables.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/GraphResources.h"

#include <array>
#include <cstdint>
#include <map>
#include <span>
#include <string_view>
#include <tuple>
#include <utility>

namespace SceneRenderer::Family
{
	struct Geometry;
}

namespace RenderGraph::Engine::ImageSpace
{
	/** @brief Groups a frame's description turns on or off together. */
	namespace ChainGroup
	{
		inline constexpr std::uint8_t kComposite = 0;
		inline constexpr std::uint8_t kPreSlot = 1;    // + the slot, 0 to 7
		inline constexpr std::uint8_t kLdrSlot = 9;    // + the slot - 3, slots 3 to 7
		inline constexpr std::uint8_t kHdrCopy = 14;   // the copy in the HDR effect's place
		inline constexpr std::uint8_t kHdr = 15;       // downsample and all luminance levels but the last
		inline constexpr std::uint8_t kHdrLum = 16;    // last level by the luminance shader, no adapted luminance yet
		inline constexpr std::uint8_t kHdrAdapt = 17;  // last level by the light adaptation
		inline constexpr std::uint8_t kBloom = 18;     // + the radius index, 0 to 6
		inline constexpr std::uint8_t kTonemap = 25;
		inline constexpr std::uint8_t kTonemapFade = 26;
		inline constexpr std::uint8_t kTaa = 27;
		inline constexpr std::uint8_t kScreenshot = 28;
		inline constexpr std::uint8_t kCapture = 29;    // a frozen world's capture frame copies the final target into kMENUBG
		inline constexpr std::uint8_t kLensFlare = 30;  // the lens flares' visibility and sprite passes
		inline constexpr std::uint8_t kCount = 31;
	}

	/** @brief What the chain's registration is a function of (StepGroup). */
	struct ChainKey
	{
		Frame::Vars::Extent2D display{};
		// kMAIN's size (Frame::Vars::WorldSize), for the draws before the upscale.
		Frame::Vars::Extent2D world{};
		bool hdr = false;  // HDR Display's scene texture is the final target
		std::uint32_t levels = 0, effects = 0, states = 0;
		// The steps whose histories the revision makes at full size (TemporalOf).
		bool taa = false, taaWater = false;
		bool ldrSlots = false;  // slots 3 to 7 draw after the tonemap, else before it
		// The world has the display's size and no SDK upscaler writes the display colour, so refraction reads kMAIN.
		bool refractionDirect = false;
		// PostProcessingPasses::PostsScene: the tonemap has the steps that read PostedScene.
		bool posted = false;
		friend bool operator==(const ChainKey&, const ChainKey&) = default;

		/** @brief HDR Display's scene texture, else kFRAMEBUFFER. */
		std::int32_t Final() const { return hdr ? kHdrSceneOutput : static_cast<std::int32_t>(RE::RENDER_TARGET::kFRAMEBUFFER); }
	};

	/** @brief The three parts share the post stage's rows, in order. */
	struct ChainBuild : StepBuild<ChainKey, 3>
	{
		// Part 2's entries, or kNoCopy.
		std::uint16_t captureEntry = kNoCopy;
		std::uint16_t throughEntry = kNoCopy;
	};

	struct ChainSteps
	{
		StepGroup<ChainBuild> group;
		OwnedTarget bloom, bloomSwap, dofDown, dofSwap;
		std::array<OwnedTarget, 2> taaHistory;
		OwnedTarget getHitA, getHitB, getHitSwap, fullBlurDown, fullBlurSwap;
		// Each has its image's size and format, for a texel copy back.
		OwnedTarget hdrScratch, ldrScratch;
		// PostedScene. Only made with Post Processing.
		OwnedTarget posted;
		// Published for DCLF's character light, which reads it in place of the engine's target.
		std::array<OwnedTarget, 2> adapt;
		// Stand in for kTEMPORAL_AA_WATER_1 and _2, which the engine makes only with bTAAWater on at boot. The console (ttaaw) turns the form on at
		// any time.
		std::array<OwnedTarget, 2> taaWaterHistory;
		// True for ISBlurN, false for ISNonHDRBlurN.
		std::array<bool, 7> blurHdr{};
		bool inEndOfFrame = false, inHdr = false;
		bool captureFrame = false;
		bool scratchWritten = false, scratchRead = false;  // by the routed tonemap; by a routed TAA or depth of field
	};

	ChainSteps& Chain();

	std::uint8_t SlotGroup(std::uint32_t a_slot, bool a_ldr);

	inline constexpr std::array<std::string_view, 2> kAdaptedIds{ "ImageSpace::AdaptedLuminance0", "ImageSpace::AdaptedLuminance1" };

	/** @brief Setup. */
	void DeclareChainSteps();

	/** @brief By radius index (3 to 15 pixels). */
	inline constexpr std::array<Effects::ImageSpaceEffectEnum, 7> kBrightPasses{ Effects::ISBrightPassBlur3, Effects::ISBrightPassBlur5, Effects::ISBrightPassBlur7,
		Effects::ISBrightPassBlur9, Effects::ISBrightPassBlur11, Effects::ISBrightPassBlur13, Effects::ISBrightPassBlur15 };
	inline constexpr std::array<Effects::ImageSpaceEffectEnum, 7> kBloomBlurs{ Effects::ISBlur3, Effects::ISBlur5, Effects::ISBlur7, Effects::ISBlur9, Effects::ISBlur11,
		Effects::ISBlur13, Effects::ISBlur15 };

	/** @brief The engine's target for the last of a_levels luminance levels of a_parity. */
	constexpr std::int32_t HdrLastTarget(std::uint32_t a_levels, std::uint32_t a_parity)
	{
		return RE::RENDER_TARGET::kHDR_DOWNSAMPLE1 + static_cast<std::int32_t>(a_levels) - 1 + 2 * static_cast<std::int32_t>(a_parity);
	}

	/** @brief Whether the last level's targets of both parities exist for a_levels levels. */
	constexpr bool HdrLevelsFit(std::uint32_t a_levels)
	{
		return a_levels > 0 && HdrLastTarget(a_levels, 1) <= RE::RENDER_TARGET::kHDR_DOWNSAMPLE13;
	}

	/** @brief The engine's targets in a menu scene, CS's own in the world chain. */
	struct HdrStepTargets
	{
		std::array<StepTexture, 2> adapted;  // the last level's adapted luminance of each parity
		StepTexture bloomSwap, bloom;
	};

	/** @brief The world chain, or a menu scene from source into final. */
	struct HdrPlace
	{
		bool menu = false;
		std::int32_t source = -1, final = -1;
	};

	struct HdrStep
	{
		StepKey key;
		std::uint8_t group = 0;
	};

	/**
	* @brief The key of an HDR effect step: the downsample, luminance level a_level of a_levels or its light adaptation, a bloom bright pass or blur,
	* a tonemap. The last level, the bright passes and the tonemap carry a_parity. The world chain keys the tonemap by its
	* parity, a menu scene the downsample and tonemap by its targets. Empty for any other effect.
	*/
	std::optional<HdrStep> HdrStepOf(const HdrPlace& a_place, Effects::ImageSpaceEffectEnum a_effect, std::uint32_t a_parity, std::uint32_t a_level = 0,
		std::uint32_t a_levels = 0);

	/** @brief The HDR effect's steps after its downsample, in the engine's order. a_add(step, desc) takes each, keyed for a_place. */
	template <class Add>
	void AddHdrSteps(const HdrPlace& a_place, std::uint32_t a_levels, const HdrStepTargets& a_targets, Add&& a_add)
	{
		using E = Effects;
		using T = RE::RENDER_TARGET;
		const auto engine = [](std::int32_t a_target) { return StepTexture::Engine(a_target); };
		constexpr StepSampler kPoint{ 0, 0 }, kLinear{ 0, 1 };
		constexpr std::int32_t kDownsample = T::kHDR_DOWNSAMPLE0, kFirstLevel = T::kHDR_DOWNSAMPLE1;
		const auto levelEffect = [](std::uint32_t a_level) { return a_level == 0 ? E::ISHDRDownSample4RGB2Lum : E::ISHDRDownSample16Lum; };
		const auto levelInput = [&](std::uint32_t a_level) { return a_level == 0 ? kDownsample : kFirstLevel + static_cast<std::int32_t>(a_level) - 1; };
		const auto step = [&](E::ImageSpaceEffectEnum a_effect, std::uint32_t a_parity, std::uint32_t a_level = 0) {
			return *HdrStepOf(a_place, a_effect, a_parity, a_level, a_levels);
		};
		for (std::uint32_t level = 0; level + 1 < a_levels; ++level) {
			StepDesc d{ .name = fmt::format("hdr.luminance{}", level), .output = engine(kFirstLevel + static_cast<std::int32_t>(level)) };
			d.Read(0, engine(levelInput(level)), level == 0 ? kLinear : kPoint);
			a_add(step(levelEffect(level), 0, level), std::move(d));
		}
		if (HdrLevelsFit(a_levels)) {
			const auto lastLevel = a_levels - 1;
			for (std::uint16_t p = 0; p < 2; ++p) {
				StepDesc l{ .name = fmt::format("hdr.luminance{}.p{}", lastLevel, p), .output = a_targets.adapted[p] };
				l.Read(0, engine(levelInput(lastLevel)), lastLevel == 0 ? kLinear : kPoint);
				a_add(step(levelEffect(lastLevel), p, lastLevel), std::move(l));
				StepDesc a{ .name = fmt::format("hdr.adapt.p{}", p), .output = a_targets.adapted[p] };
				a.Read(0, engine(levelInput(lastLevel)), kLinear);
				a.inputs[1] = a_targets.adapted[1 - p];
				a_add(step(E::ISHDRDownSample16LightAdapt, p, lastLevel), std::move(a));
			}
		}
		for (std::uint8_t r = 0; r < 7; ++r) {
			for (std::uint16_t p = 0; p < 2; ++p) {
				StepDesc b{ .name = fmt::format("bloom{}.bright.p{}", r, p), .output = a_targets.bloomSwap };
				b.inputs[0] = engine(kDownsample);
				b.inputs[1] = a_targets.adapted[p];
				a_add(step(kBrightPasses[r], p), std::move(b));
			}
			StepDesc d{ .name = fmt::format("bloom{}.blur", r), .output = a_targets.bloom };
			d.inputs[0] = a_targets.bloomSwap;
			a_add(step(kBloomBlurs[r], 0), std::move(d));
		}
	}

	/**
	* @brief Stages a chain step in the build the frame runs. The tonemap, TAA and the depth of field take their routed form when the held build has
	* it. Returns whether the pass was queued: a step that lags draws nothing this frame.
	*/
	bool StageChainKey(StepKey a_key, std::uint8_t a_group, std::size_t a_effect, const StepInput& a_input);

	/**
	* @brief Stages the visibility pass, which writes kLENSFLAREVIS's channel a_channel, and one pass that draws a_sprites from a record for each.
	* A sprite that cannot be drawn is left out.
	*/
	void StageLensFlares(std::uint32_t a_channel, const StepInput& a_visibility, std::span<const StepInput> a_sprites);

	/** @brief For radius index a_radiusIndex (0 to 6). Render owner. */
	Effects::ImageSpaceEffectEnum SlotBlurOf(std::uint32_t a_radiusIndex);

	/** @brief In a routed frame whose TAA and depth of field drew nothing, copies the scratch into the final target. Render owner. */
	void OpenThrough();

	/** @brief OpenThrough without the flush, for a draw after it in the same batch. Returns whether it was needed. Render owner. */
	bool QueueThrough();

	/**
	* @brief Runs the frozen background copy. Without it in the schedule the request stays due (PostChain::MenuBackground), so the next frozen
	* frame draws the world again. Render owner.
	*/
	void OpenCapture();

	struct ChainHdrGuard
	{
		ChainHdrGuard() : active(Chain().inEndOfFrame)
		{
			if (active)
				Chain().inHdr = true;
		}
		~ChainHdrGuard()
		{
			if (active)
				Chain().inHdr = false;
		}
		bool active = false;
	};

	/** @brief Nulls when CS does not own the pair. Render owner. */
	std::array<const GraphResources::Resource*, 2> AdaptedPairOf();

	/** @brief Latches a_sprite's shape. Returns why it cannot, or empty. a_owners is Family::Owners. */
	std::string LatchShape(const NativeSteps::Sprite& a_sprite, ::SceneRenderer::Family::Geometry& a_geometry, std::vector<std::shared_ptr<const void>>& a_owners);
}
