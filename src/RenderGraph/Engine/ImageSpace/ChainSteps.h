#pragma once

#include "RenderGraph/Engine/ImageSpace/Core.h"
#include "RenderGraph/Engine/ImageSpace/Steps.h"
#include "RenderGraph/Engine/ImageSpace/WorldSteps.h"
#include "RenderGraph/Frame/PostChain.h"
#include "RenderGraph/Frame/Variables.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/GraphResources.h"

#include <array>
#include <cstdint>
#include <map>
#include <string_view>
#include <tuple>
#include <utility>

namespace RenderGraph::Engine::ImageSpace
{
	/** @brief Groups a frame's description turns on or off together. */
	namespace ChainGroup
	{
		inline constexpr std::uint8_t kComposite = 0;
		inline constexpr std::uint8_t kPreSlot = 1;   // + the slot, 0 to 7
		inline constexpr std::uint8_t kLdrSlot = 9;   // + the slot - 3, slots 3 to 7
		inline constexpr std::uint8_t kHdrCopy = 14;  // the copy in the HDR effect's place
		inline constexpr std::uint8_t kHdr = 15;      // downsample and all luminance levels but the last
		inline constexpr std::uint8_t kHdrLum = 16;   // last level by the luminance shader, no adapted luminance yet
		inline constexpr std::uint8_t kHdrAdapt = 17; // last level by the light adaptation
		inline constexpr std::uint8_t kBloom = 18;    // + the radius index, 0 to 6
		inline constexpr std::uint8_t kTonemap = 25;
		inline constexpr std::uint8_t kTonemapFade = 26;
		inline constexpr std::uint8_t kTaa = 27;
		inline constexpr std::uint8_t kScreenshot = 28;
		inline constexpr std::uint8_t kUpsample = 29;
		inline constexpr std::uint8_t kCapture = 30;  // a frozen world's capture frame copies the final target into kMENUBG
		inline constexpr std::uint8_t kLensFlare = 31;  // the lens flares' visibility and sprite passes
		inline constexpr std::uint8_t kIblf = 32;       // the image-based lens flares' downsamples, flares, blurs and sums
		inline constexpr std::uint8_t kSaoCs = 33;      // the compute SAO, which Main::Draw runs before the chain
		inline constexpr std::uint8_t kCount = 34;
	}

	/**
	* @brief What the chain's registration is a function of. Its three clients are declared on these variables (Frame/Declare.h), so
	* a change registers them again when a revision starts, and the revision switches the new builds in.
	*/
	struct ChainKey
	{
		Frame::Vars::Extent2D display{};
		Frame::Vars::TargetIdentity hdr{};  // HDR Display's scene texture, the final target while HDR is on
		std::uint32_t levels = 0, effects = 0, states = 0;
		friend bool operator==(const ChainKey&, const ChainKey&) = default;
	};

	/** @brief The chain's build for a key. Its three parts share the post stage's rows, in order. */
	struct ChainBuild : StepBuild<ChainKey, 3>
	{
		std::uint32_t levels = 0;
		// Part 2's frozen background copy and the routed build's pass-through copy, or kNoCopy.
		std::uint16_t captureEntry = kNoCopy;
		std::uint16_t throughEntry = kNoCopy;
	};

	struct ChainSteps
	{
		StepGroup<ChainBuild> group;
		// The newest build's sizes, final target and HDR scene texture (null while HDR is off). Its specs and the hooks read them.
		std::uint32_t width = 0, height = 0, finalWidth = 0, finalHeight = 0, levels = 0;
		std::int32_t final = RE::RENDER_TARGET::kFRAMEBUFFER;
		ID3D11Texture2D* hdrTarget = nullptr;
		DXGI_FORMAT hdrFormat = DXGI_FORMAT_UNKNOWN;
		OwnedTarget bloom, bloomSwap, dofDown, dofSwap;
		std::array<OwnedTarget, 2> taaHistory;
		OwnedTarget getHitA, getHitB, getHitSwap, fullBlurDown, fullBlurSwap;
		// Each scratch matches its image's size and format, so the copy back is a plain texel copy.
		OwnedTarget hdrScratch, ldrScratch;
		// The adapted luminance pair, published for DCLF's character light, which reads it in place of the engine's target.
		std::array<OwnedTarget, 2> adapt;
		// The compute SAO's own textures. The engine's SAO targets have no memory (the pixel SAO port has its own), and nothing
		// later reads the compute SAO's results. History by downscale + 2 x parity, the others by downscale.
		std::array<OwnedTarget, 4> saoCsHistory;
		std::array<OwnedTarget, 2> saoCsTemp, saoCsOut;
		// The TAA water form's history, standing in for kTEMPORAL_AA_WATER_1 and _2 ([0] and [1]). The engine makes those only when
		// bTAAWater is on at boot, and the console (ttaaw) turns the form on at any time.
		std::array<OwnedTarget, 2> taaWaterHistory;
		// From ImageSpaceEffectBlur's HDR flag at +0x95. True for ISBlurN, false for ISNonHDRBlurN.
		std::array<bool, 7> blurHdr{};
		bool inComposites = false, inEndOfFrame = false, inHdr = false, hdrCopy = false, copyDrawn = false;
		std::uint32_t lumLevel = 0;
		// Slot 6 or 7 while inside the full-screen blur or get-hit effect, -1 elsewhere.
		std::int32_t slotScope = -1;
		std::map<Effects::ImageSpaceEffectEnum, std::uint8_t> slotDraws;
		bool captureFrame = false;
		bool scratchWritten = false, taaRouted = false;
		// The frame's lens flare sprites so far and the vertices each draws (StageLensFlareSprite). Render owner.
		std::uint64_t lensFrame = UINT64_MAX;
		std::uint32_t lensSprites = 0, lensVerticesPerSprite = 0;
		// Whether the engine's target and blend at each lens flare pass were checked against the step's. Once a session.
		bool lensVisibilityChecked = false, lensSpriteChecked = false;
		// The kLENSFLAREVIS channel the visibility pass writes: native's gather sets it for its pass (LensFlares.cpp); the engine's draw
		// takes channel 0.
		std::uint16_t lensVisibilityChannel = 0;
		// The image-based flares' draws this frame so far, by effect, t0 and output target (IblfVariantNow). Cleared as the composites start.
		std::map<std::tuple<std::int32_t, std::int32_t, std::int32_t>, std::uint32_t> iblfDraws;
		// The compute SAO's helper (ImageSpaceManager+0x1d0) while its render function runs, else null (SaoCsGuard). Render owner.
		const std::byte* saoCsHelper = nullptr;
		// Whether the engine's bindings at each compute SAO dispatch were checked against its step's. Once a session per effect.
		std::array<bool, 4> saoCsChecked{};
	};

	ChainSteps& Chain();

	ID3D11Texture2D* ChainHdrTarget();

	std::uint8_t SlotGroup(std::uint32_t a_slot, bool a_ldr);

	/**
	* @brief Replays the engine's end-of-frame loop (SE 0x141297410) only to check it against CS's description.
	* An active effect the schedule lacks is a mismatch unless the frame's description at Begin has it, which a later build brings.
	*/
	void CheckEndOfFrame(std::int32_t a_source, std::int32_t a_final);

	inline constexpr std::array<std::string_view, 2> kAdaptedIds{ "ImageSpace::AdaptedLuminance0", "ImageSpace::AdaptedLuminance1" };

	/** @brief Setup. The kept chain textures, the adapted pair published once, and the three clients declared on their variables. */
	void DeclareChainSteps();

	/** @brief The bloom's bright passes and blurs by radius index (3 to 15 pixels). */
	inline constexpr std::array<Effects::ImageSpaceEffectEnum, 7> kBrightPasses{ Effects::ISBrightPassBlur3, Effects::ISBrightPassBlur5, Effects::ISBrightPassBlur7,
		Effects::ISBrightPassBlur9, Effects::ISBrightPassBlur11, Effects::ISBrightPassBlur13, Effects::ISBrightPassBlur15 };
	inline constexpr std::array<Effects::ImageSpaceEffectEnum, 7> kBloomBlurs{ Effects::ISBlur3, Effects::ISBlur5, Effects::ISBlur7, Effects::ISBlur9, Effects::ISBlur11,
		Effects::ISBlur13, Effects::ISBlur15 };

	/** @brief The radius index of a bloom bright pass or blur, or -1. a_bright says which of the two it is. */
	std::int32_t BloomRadiusOf(Effects::ImageSpaceEffectEnum a_effect, bool& a_bright);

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

	/** @brief Where the HDR effect's steps after the downsample write: engine targets in a menu scene, CS's own in the world chain. */
	struct HdrStepTargets
	{
		std::array<StepTexture, 2> adapted;  // the last level's adapted luminance of each parity
		StepTexture bloomSwap, bloom;
	};

	/** @brief Where an HDR effect step is drawn: the world chain's HDR effect, or a menu scene's from source into final. */
	struct HdrPlace
	{
		bool menu = false;
		std::int32_t source = -1, final = -1;
	};

	/** @brief An HDR effect step: its key, and its chain group in the world chain. */
	struct HdrStep
	{
		StepKey key;
		std::uint8_t group = 0;
	};

	/**
	* @brief The key of an HDR effect step drawn at a_place: the downsample, luminance level a_level of a_levels or the last level's
	* light adaptation, a bloom bright pass or blur, a tonemap. The last level, its adaptation, the bright passes and the tonemap carry
	* the luminance parity a_parity. a_last says whether a luminance step is the last level (by default a_level + 1 == a_levels). The
	* world chain keys the downsample by nothing and the tonemap by its parity; a menu scene keys both by its targets. Empty for an
	* effect the HDR effect does not draw.
	*/
	std::optional<HdrStep> HdrStepOf(const HdrPlace& a_place, Effects::ImageSpaceEffectEnum a_effect, std::uint32_t a_parity, std::uint32_t a_level = 0,
		std::uint32_t a_levels = 0, std::optional<bool> a_last = std::nullopt);

	/** @brief Whether a_effect is one of the HDR effect's luminance steps, whose key needs the level count. */
	constexpr bool IsLuminanceStep(Effects::ImageSpaceEffectEnum a_effect)
	{
		return a_effect == Effects::ISHDRDownSample4RGB2Lum || a_effect == Effects::ISHDRDownSample16Lum || a_effect == Effects::ISHDRDownSample16LightAdapt;
	}

	/**
	* @brief The HDR effect's steps after its downsample, in the engine's order: the luminance levels, the last level and its light
	* adaptation of each parity while HdrLevelsFit, then the bloom of each radius. a_add(step, desc) takes each, keyed for a_place.
	*/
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
			d.inputs[0] = engine(levelInput(level));
			d.samplers[0] = level == 0 ? kLinear : kPoint;
			a_add(step(levelEffect(level), 0, level), std::move(d));
		}
		if (HdrLevelsFit(a_levels)) {
			const auto lastLevel = a_levels - 1;
			for (std::uint16_t p = 0; p < 2; ++p) {
				StepDesc l{ .name = fmt::format("hdr.luminance{}.p{}", lastLevel, p), .output = a_targets.adapted[p] };
				l.inputs[0] = engine(levelInput(lastLevel));
				l.samplers[0] = lastLevel == 0 ? kLinear : kPoint;
				a_add(step(levelEffect(lastLevel), p, lastLevel), std::move(l));
				StepDesc a{ .name = fmt::format("hdr.adapt.p{}", p), .output = a_targets.adapted[p] };
				a.inputs[0] = engine(levelInput(lastLevel));
				a.inputs[1] = a_targets.adapted[1 - p];
				a.samplers[0] = kLinear;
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

	bool ChainStepNow();

	/**
	* @brief Captures the constants the engine bound and stages them for the step's pass in the build the frame runs, then withholds
	* the engine's draw. A draw with no pass, or of a group the frame's description at Begin has off, is a mismatch.
	*/
	bool TakeChainStep(std::size_t a_effect, bool a_compute, std::array<std::uint32_t, 3> a_groups);

	/**
	* @brief Stages a chain step by its key in the build the frame runs: the engine's draw (TakeChainStep) or a native step
	* (NativePost.cpp). The tonemap and TAA take their routed form when the held build has it.
	*/
	bool StageChainKey(StepKey a_key, std::uint8_t a_group, std::size_t a_effect, bool a_compute, std::array<std::uint32_t, 3> a_groups);

	/** @brief Whether a draw is a lens flare step: BSLensFlare's frame function runs inside RenderWorldPostProcess. Render owner. */
	bool LensFlareStepNow(std::size_t a_effect);

	/**
	* @brief Matches a lens flare draw to its pass in the build the frame runs. The visibility pass stages like any step. Each sprite
	* stages a record for the one sprite pass. Withholds the engine's draw.
	*/
	bool TakeLensFlareStep(std::size_t a_effect);

	/** @brief Whether a dispatch is a compute SAO step: the compute SAO's render function is running (SaoCsGuard). Render owner. */
	bool SaoCsStepNow();

	/**
	* @brief Matches a compute SAO dispatch to its pass in the build the frame runs, by the downscale flag and the helper's parity, and
	* stages its constants and group counts. Withholds the engine's dispatch. Its batch runs with the composites' (LeaveScope).
	*/
	bool TakeSaoCsStep(std::size_t a_effect, std::array<std::uint32_t, 3> a_groups);

	/** @brief Marks the dispatches inside the compute SAO's render function as its steps. Render owner. */
	struct SaoCsGuard
	{
		explicit SaoCsGuard(void* a_helper) : active(a_helper && IS().on && FrameAnchors::IsRenderOwner())
		{
			if (active)
				Chain().saoCsHelper = static_cast<const std::byte*>(a_helper);
		}
		~SaoCsGuard()
		{
			if (active)
				Chain().saoCsHelper = nullptr;
		}
		bool active = false;
	};

	/** @brief In a routed frame with no TAA, copies the scratch into the final target. Render owner. */
	void OpenThrough();

	/** @brief Runs the frozen background copy last in the post stage. Without it in the schedule this capture is lost and logged. Render owner. */
	void OpenCapture();

	struct ChainCompositesGuard
	{
		ChainCompositesGuard() : active(IS().on && Frame::PostChain::InChain() && FrameAnchors::IsRenderOwner())
		{
			if (active) {
				Chain().inComposites = true;
				Chain().iblfDraws.clear();
			}
		}
		~ChainCompositesGuard()
		{
			if (!active)
				return;
			Chain().inComposites = false;
			// Tap now, before the PostProcessing and Upscale steps. A scope still open around the composites would tap it after them.
			if (!IS().post[static_cast<std::size_t>(PostPart::Composites)].batch.empty())
				Flush();
		}
		bool active = false;
	};

	struct ChainHdrGuard
	{
		ChainHdrGuard() : active(Chain().inEndOfFrame)
		{
			if (active) {
				Chain().inHdr = true;
				Chain().lumLevel = 0;
			}
		}
		~ChainHdrGuard()
		{
			if (active)
				Chain().inHdr = false;
		}
		bool active = false;
	};

	/** @brief Hooks the Render of the full-screen blur and get-hit effects (vtable slot 1). */
	struct ChainSlotGuard
	{
		explicit ChainSlotGuard(std::int32_t a_slot) : active(Chain().inEndOfFrame && !Chain().inHdr)
		{
			if (active) {
				Chain().slotScope = a_slot;
				Chain().slotDraws.clear();
			}
		}
		~ChainSlotGuard()
		{
			if (active)
				Chain().slotScope = -1;
		}
		bool active = false;
	};

	/** @brief The adapted pair's twins, or nulls when CS does not own the pair. Render owner. */
	std::array<const GraphResources::Resource*, 2> AdaptedPairOf();

	/** @brief The engine target the pair's a_parity stands in for, with the levels of the build the frame holds for the HDR part. -1 for none. */
	std::int32_t AdaptedEngineTargetOf(std::uint32_t a_parity);

	/** @brief Empty when CS does not own the pair or a_view is another target. Render owner. */
	std::string_view AdaptedLuminanceIdOf(const ID3D11ShaderResourceView* a_view);
}
