#pragma once

#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/FrameDescription.h"
#include "RenderGraph/Frame/Recipe.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/FrameAnchorsHost.h"
#include "RenderGraph/RenderGraphRuntime.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <string_view>

/**
* @brief CS's whole frame in one constexpr table, from which everything else is derived. A stage is a CS stage, with one graph and one
* ticket, or the scene renderer's epochs. A CS stage is an ordered list of steps, and a step is one engine hook: an anchor with
* the client ids it holds, or a point that ends the stage. A client may register only where a step names it.
*
* Keep this header free of ORG includes.
*/
namespace RenderGraph::Frame::Recipes::Table
{
	using Anchor = FrameAnchors::Anchor;
	using Segment = RenderGraphRuntime::Segment;

	// Room for a few more. Raise one when a step or stage is full.
	inline constexpr std::size_t kMaxNames = 16;
	inline constexpr std::size_t kMaxSteps = 38;
	inline constexpr std::size_t kMaxEpochs = 10;

	/** @brief In no particular order; the unused tail is empty. */
	using Names = std::array<std::string_view, kMaxNames>;

	constexpr bool Has(const Names& a_names, std::string_view a_id)
	{
		return !a_id.empty() && std::ranges::contains(a_names, a_id);
	}

	struct Step
	{
		Anchor anchor = Anchor::Count;  // Count for a point step
		Names clients{};
		bool whole = false;  // no other stage has a step at the anchor
		bool point = false;  // a CS point that is no anchor: holds no passes and ends the stage
		// Takes taps only until a later step of its stage has tapped this frame. The anchor's next step takes the rest.
		bool untilLater = false;
		// Takes instanceCount taps in a frame. The anchor's next step takes the rest.
		bool nextWhenFull = false;
		// The instances this step makes and taps. A count of 0 means every one from firstInstance. Two steps at one anchor give the same
		// client disjoint ranges.
		std::uint8_t firstInstance = 0;
		std::uint8_t instanceCount = 0;

		constexpr bool Empty() const { return anchor == Anchor::Count && !point; }
	};

	/** @brief A CS stage's own graph, or one of the scene renderer's. */
	struct Epoch
	{
		Segment segment = Segment::Count;
		// The fragment source must cover it whenever it draws. At the adoption point it names the frames without it (not drawing yet, a
		// load screen up); any other uncovered frame is TapError::Uncovered.
		bool covered = false;
	};

	/** @brief A CS stage ends before the epochs of any later stage, if its point did not end it (FrameAnchors::BeforeGpuWork). */
	struct Stage
	{
		StageId id = StageId::Count;
		Owner owner = Owner::Cs;
		std::string_view name;
		// For a CS stage. Count for the scene renderer's.
		SegmentId segment = SegmentId::Count;
		FrameAnchors::SegmentNames names{};
		std::array<Step, kMaxSteps> steps{};
		// The window opens only once every earlier stage has ended. Without this, an earlier stage that staged nothing doesn't hold it back.
		bool opensLast = false;
		// Switches a new description in for every frame slot at once. For the UI stage, whose description follows the frame kind.
		bool switchesEverySlot = false;
		// The steps before the first one at this anchor take taps only in a kind that draws the world, until FrameAnchors::EndWorldSteps.
		Anchor worldUntil = Anchor::Count;
		std::string_view commit;  // where it commits, for the recipe print
		std::array<Epoch, kMaxEpochs> epochs{};
	};

	constexpr Segment StageSegment(SegmentId a_segment) { return RenderGraphRuntime::StageSegment(static_cast<std::uint32_t>(a_segment)); }

	constexpr Epoch Own(Segment a_segment) { return { a_segment }; }
	/** @brief An epoch that the source covers whenever it draws. Own is for one it may leave out. */
	constexpr Epoch Covered(Segment a_segment) { return { a_segment, true }; }

	/** @brief In frame order. Recipe order is pass order. */
	inline constexpr std::array<Stage, kStages> kStageTable{ {
		{ .id = StageId::Shadows,
			.owner = Owner::Fragment,
			.name = "shadows",
			.commit = "Drawcall Limit Fix's shadow views",
			.epochs = { Covered(Segment::ShadowView) } },
		// The frame's start, the EarlyPrepass clients, then the main depth clear, which must reach the GPU before the Z-prepass draws, so this
		// commits before it.
		{ .id = StageId::PreDepth,
			.owner = Owner::Cs,
			.name = "pre-depth",
			.segment = SegmentId::PreDepth,
			.names = { "CS segment: pre-depth", "CS segment: pre-depth inputs", "FrameSegments::PreDepth / " },
			.steps = { {
				{ .anchor = Anchor::ImageSpace, .clients = { "cs.engine.imagespace.facetint" } },
				{ .anchor = Anchor::ReflectionsPrepass, .clients = { "cs.cloud-shadows", "cs.view-atmosphere.reflection" }, .whole = true },
				{ .anchor = Anchor::SkyReflections, .clients = { "cs.sky.faces" }, .whole = true },
				{ .anchor = Anchor::ImageSpace, .clients = { "cs.engine.imagespace.start" } },
				// The clears that DCLF's shadow view does not host, before the volumetric shadows read the maps.
				{ .anchor = Anchor::EngineShadowClear, .clients = { "cs.engine.skeleton.pre-depth-shadows" } },
				{ .anchor = Anchor::EarlyPrepass,
					.clients = { "cs.emat.height-bounds", "cs.emat.terrain-vt.ground", "cs.grass-collision", "cs.llf.local-shadows", "cs.physical-sky.luts", "cs.terrain-blending.terrain-depth-clear",
						"cs.terrain-shadows", "cs.volumetric-shadows" },
					.whole = true },
				{ .anchor = Anchor::EngineFrameClear, .clients = { "cs.engine.skeleton.pre-depth" } },
				{ .point = true },
			} },
			.commit = "just before DCLF's Z-prepass, or Main::RenderDepth's end",
			.epochs = { Own(StageSegment(SegmentId::PreDepth)) } },
		{ .id = StageId::Depth,
			.owner = Owner::Fragment,
			.name = "depth",
			.commit = "Main::RenderDepth",
			// The terrain bake runs only in frames with pages over loaded land. A page it did not draw is asked for again.
			.epochs = { Covered(Segment::ZPrepass), Own(Segment::TerrainBake) } },
		// The sky batch does not run every frame, so this ends at a point before DCLF's main opaque epoch or a later stage.
		{ .id = StageId::PreMain,
			.owner = Owner::Cs,
			.name = "pre-main",
			.segment = SegmentId::PreMain,
			.names = { "CS segment: pre-main", "CS segment: pre-main inputs", "FrameSegments::PreMain / " },
			.steps = { {
				{ .anchor = Anchor::EngineDepthCopy, .clients = { "cs.engine.skeleton.depth-copy" } },
				{ .anchor = Anchor::DepthDone, .clients = { "cs.terrain-blending" }, .whole = true },
				{ .anchor = Anchor::EngineDraws, .clients = { "cs.engine.skeleton.engine-draws", "cs.shadow-mask.world" } },
				{ .anchor = Anchor::Prepass,
					.clients = { "cs.deferred.clears", "cs.emat.terrain-vt", "cs.engine.skeleton.prepass", "cs.exp-height-fog", "cs.ibl", "cs.llf.light-culling", "cs.physical-sky",
						"cs.physical-sky.cloud-maps", "cs.physical-sky.clouds", "cs.screen-space-shadows", "cs.screen-space-shadows.local-contact",
						"cs.skylighting", "cs.view-atmosphere" },
					.whole = true },
				{ .anchor = Anchor::Sky, .clients = { "cs.sky.main" }, .whole = true },
				{ .point = true },
			} },
			.commit = "just before DCLF's main opaque epoch (the main pass's sky)",
			.epochs = { Own(StageSegment(SegmentId::PreMain)) } },
		{ .id = StageId::Opaque, .owner = Owner::Fragment, .name = "opaque", .commit = "the main pass's opaque batches", .epochs = { Covered(Segment::MainOpaque) } },
		// Its water passes draw DCLF's claimed water too, so it commits just before DCLF's forward epoch.
		{ .id = StageId::Deferred,
			.owner = Owner::Cs,
			.name = "deferred+water",
			.segment = SegmentId::Deferred,
			.names = { "CS stage: deferred+water", "CS stage: deferred+water inputs", "FrameSegments::Deferred / " },
			.steps = { {
				{ .anchor = Anchor::DeferredPasses,
					.clients = { "cs.dyncubemaps", "cs.emat.terrain-vt.feedback", "cs.engine.skeleton.opaque-depth-copy", "cs.ssgi", "cs.subsurface", "cs.test.ray-probe" },
					.whole = true },
				// Physical Sky's aerial perspective comes right after the composite, which is built without it (PhysicalSkyPasses).
				{ .anchor = Anchor::DeferredComposite, .clients = { "cs.deferred", "cs.physical-sky.composite" }, .whole = true },
				{ .anchor = Anchor::PostComposite, .clients = { "cs.e11-rays", "cs.test.gpu-load" }, .whole = true },
				// The world membranes come before the water mask (MenuScenesMembranes.cpp, DrawWorldMembranes).
				{ .anchor = Anchor::EngineDraws, .clients = { "cs.engine.skeleton.engine-draws", "cs.water.mask", "cs.menu-scenes.world-membrane" } },
				{ .anchor = Anchor::ImageSpace, .clients = { "cs.engine.imagespace.world.scopes" } },
				{ .anchor = Anchor::EngineCopy, .clients = { "cs.engine.skeleton.main-copy" } },
				{ .anchor = Anchor::EngineDraws, .clients = { "cs.water.surface" } },
				{ .anchor = Anchor::ImageSpace, .clients = { "cs.engine.skeleton.image-space", "cs.engine.imagespace.world.water" } },
				// The medium goes into kMAIN after the water is blended in (ViewAtmosphere::CompositeAfterWater).
				{ .anchor = Anchor::EngineDraws, .clients = { "cs.view-atmosphere.composite" } },
				// The holes and membranes of block-out hosts, right before DCLF's forward epoch draws the hosts (DrawWorldBlockOut).
				{ .anchor = Anchor::EngineDraws, .clients = { "cs.menu-scenes.world-block-out" } },
				{ .point = true },
			} },
			.commit = "the main pass's blended draw (just before DCLF's forward epoch)",
			.epochs = { Own(StageSegment(SegmentId::Deferred)) } },
		{ .id = StageId::Forward, .owner = Owner::Fragment, .name = "forward", .commit = "the main pass's blended draw", .epochs = { Covered(Segment::Forward) } },
		// The sun occlusion query must reach the GPU before first-person geometry occludes the sun. Under water the main pass's blended
		// draw comes first, so the water steps land here instead.
		{ .id = StageId::Sun,
			.owner = Owner::Cs,
			.name = "sun",
			.segment = SegmentId::Sun,
			.names = { "CS stage: sun", "CS stage: sun inputs", "FrameSegments::Sun / " },
			.steps = { {
				{ .anchor = Anchor::EngineDraws, .clients = { "cs.precipitation" } },
				// The rain beyond the engine's volume.
				{ .anchor = Anchor::EngineDraws, .clients = { "cs.real-rain" } },
				{ .anchor = Anchor::EngineCopy, .clients = { "cs.engine.skeleton.main-copy" } },
				{ .anchor = Anchor::EngineDraws, .clients = { "cs.water.surface" } },
				{ .anchor = Anchor::ImageSpace, .clients = { "cs.engine.skeleton.image-space", "cs.engine.imagespace.world.water" } },
				{ .anchor = Anchor::EngineDraws, .clients = { "cs.view-atmosphere.composite" } },
				// The post-resolve's last batch.
				{ .anchor = Anchor::EngineDraws, .clients = { "cs.sky.glare" } },
				{ .anchor = Anchor::EngineQueries, .clients = { "cs.sky.sun" } },
				{ .point = true },
			} },
			.commit = "just before DCLF's first-person epoch, or RenderWorldPostProcess' entry",
			.epochs = { Own(StageSegment(SegmentId::Sun)) } },
		{ .id = StageId::FirstPerson, .owner = Owner::Fragment, .name = "first person", .commit = "Main::RenderFirstPersonView", .epochs = { Covered(Segment::FirstPerson) } },
		// Post and UI, one stage. World frames start at RenderWorldPostProcess (SE 100430, AE 107148). Outside them the post steps' clients
		// have no passes.
		{ .id = StageId::Ui,
			.owner = Owner::Cs,
			.name = "post+UI",
			.segment = SegmentId::Ui,
			.names = { "CS stage: post+UI", "CS stage: post+UI inputs", "FrameSegments::Ui / " },
			.steps = { {
				// Before the post chain.
				{ .anchor = Anchor::EngineCopy, .clients = { "cs.engine.skeleton.main-copy" } },
				// First person's sun glare.
				{ .anchor = Anchor::EngineDraws, .clients = { "cs.sky.glare" } },
				{ .anchor = Anchor::VolumetricLighting, .clients = { "cs.volumetric-lighting" }, .whole = true },
				{ .anchor = Anchor::ImageSpace, .clients = { "cs.engine.imagespace.post.composites" } },
				{ .anchor = Anchor::Upscale, .clients = { "cs.upscaling.evaluate", "cs.upscaling.display", "cs.engine.display-fill" }, .whole = true },
				{ .anchor = Anchor::ImageSpace, .clients = { "cs.engine.imagespace.post.hdr" } },
				{ .anchor = Anchor::Tonemap, .clients = { "cs.effects11", "cs.pp" } },
				{ .anchor = Anchor::ImageSpace, .clients = { "cs.engine.imagespace.post.final", "cs.engine.skeleton.post-chain" } },
				// The picture without the HUD, with the pre-exposure divided out, then frame generation's inputs pass, which reads it. The
				// screenshot takes the clean scene here too.
				{ .anchor = Anchor::FrameGeneration,
					.clients = { "cs.upscaling.frame-generation", "cs.screenshot.clean" },
					.whole = true },
				{ .anchor = Anchor::EngineDraws, .clients = { "cs.blood-splatter" } },
				// The book menu's page copies come before the displays that draw the pages' text over them.
				{ .anchor = Anchor::ImageSpace, .clients = { "cs.engine.imagespace.frozen", "cs.engine.imagespace.book" } },
				{ .anchor = Anchor::EngineFrameClear, .clients = { "cs.engine.skeleton.menu-start" } },
				// The local map, before the displays that show it. Before the first of them, so it takes none of the displays' places in a frame
				// with menu scenes.
				{ .anchor = Anchor::EngineDraws, .clients = { "cs.menu-scenes.local-map", "cs.menu-scenes.local-map-fog" } },
				{ .anchor = Anchor::ImageSpace, .clients = { "cs.engine.imagespace.localmap" } },
				// Each display step but the last hands what is past its instances to the next, so a frame without a menu scene can draw as many
				// displays as one with it.
				{ .anchor = Anchor::Interface, .clients = { "cs.scaleform" }, .whole = true, .untilLater = true, .nextWhenFull = true, .firstInstance = 16, .instanceCount = 16 },
				// The first menu 3D scene, which may be a loading screen's with shadows, TAA and HDR.
				{ .anchor = Anchor::EngineFrameClear, .clients = { "cs.engine.skeleton.menu-scene" } },
				{ .anchor = Anchor::EngineDraws, .clients = { "cs.menu-scenes.menu-shadow" } },
				{ .anchor = Anchor::EngineDraws, .clients = { "cs.menu-scenes.menu-depth" } },
				{ .anchor = Anchor::EngineDraws, .clients = { "cs.shadow-mask.menu" } },
				{ .anchor = Anchor::EngineDraws, .clients = { "cs.menu-scenes.menu-colour" }, .nextWhenFull = true, .firstInstance = 0, .instanceCount = 1 },
				{ .anchor = Anchor::ImageSpace, .clients = { "cs.engine.imagespace.menu" } },
				{ .anchor = Anchor::EngineFrameClear, .clients = { "cs.engine.skeleton.menu-after" } },
				{ .anchor = Anchor::Interface, .clients = { "cs.scaleform" }, .whole = true, .untilLater = true, .nextWhenFull = true, .firstInstance = 0, .instanceCount = 16 },
				// A plugin may draw the game's one menu scene again between or after the movies, so further scenes and movies alternate here in
				// call order (kMenuScenePlaces, MenuScenes.h).
				{ .anchor = Anchor::EngineDraws, .clients = { "cs.menu-scenes.menu-colour" }, .nextWhenFull = true, .firstInstance = 1, .instanceCount = 1 },
				{ .anchor = Anchor::Interface, .clients = { "cs.scaleform" }, .whole = true, .untilLater = true, .nextWhenFull = true, .firstInstance = 32, .instanceCount = 8 },
				{ .anchor = Anchor::EngineDraws, .clients = { "cs.menu-scenes.menu-colour" }, .nextWhenFull = true, .firstInstance = 2, .instanceCount = 1 },
				{ .anchor = Anchor::Interface, .clients = { "cs.scaleform" }, .whole = true, .firstInstance = 40, .instanceCount = 8 },
				{ .anchor = Anchor::ImageSpace, .clients = { "cs.engine.imagespace.facetint" } },
				{ .anchor = Anchor::Present, .clients = { "cs.bink" }, .whole = true },
				{ .anchor = Anchor::Overlay, .clients = { "cs.texture-viewer", "cs.imgui" }, .whole = true },
				{ .anchor = Anchor::HDROutput, .clients = { "cs.hdr" }, .whole = true },
				{ .point = true },
			} },
			.opensLast = true,
			.switchesEverySlot = true,
			.worldUntil = Anchor::FrameGeneration,
			.commit = "just before the present",
			.epochs = { Own(StageSegment(SegmentId::Ui)) } },
	} };

	constexpr const Stage& StageOf(StageId a_stage) { return kStageTable[static_cast<std::size_t>(a_stage)]; }

	constexpr std::uint32_t StepCount(const Stage& a_stage)
	{
		std::uint32_t count = 0;
		while (count < kMaxSteps && !a_stage.steps[count].Empty())
			++count;
		return count;
	}

	/** @brief How many of the first steps are world steps (Stage::worldUntil). */
	constexpr std::uint32_t WorldSteps(const Stage& a_stage)
	{
		if (a_stage.worldUntil == Anchor::Count)
			return 0;
		std::uint32_t count = 0;
		while (count < kMaxSteps && a_stage.steps[count].anchor != a_stage.worldUntil)
			++count;
		return count;
	}

	constexpr std::uint32_t EpochCount(const Stage& a_stage)
	{
		std::uint32_t count = 0;
		while (count < kMaxEpochs && a_stage.epochs[count].segment != Segment::Count)
			++count;
		return count;
	}

	/** @brief a_segment is a SegmentId value. */
	constexpr const Stage& CsStage(std::uint32_t a_segment)
	{
		for (const auto& stage : kStageTable)
			if (static_cast<std::uint32_t>(stage.segment) == a_segment)
				return stage;
		RenderGraph::Fatal("frame recipe", "a segment is no CS stage's");
	}

	/** @brief The anchors of the stage's steps, or of its whole steps only. A bit per anchor. */
	constexpr std::uint32_t StepAnchors(std::uint32_t a_segment, bool a_wholeOnly = false)
	{
		std::uint32_t mask = 0;
		for (const auto& step : CsStage(a_segment).steps)
			if (step.anchor != Anchor::Count && (step.whole || !a_wholeOnly))
				mask |= 1u << static_cast<std::uint32_t>(step.anchor);
		return mask;
	}
	constexpr std::uint32_t WholeAnchors(std::uint32_t a_segment) { return StepAnchors(a_segment, true); }

	/** @brief The host's epoch order: every stage's epochs, in frame order. */
	constexpr std::array<Segment, static_cast<std::size_t>(Segment::Count)> Timeline()
	{
		std::array<Segment, static_cast<std::size_t>(Segment::Count)> out{};
		std::size_t n = 0;
		for (const auto& stage : kStageTable)
			for (std::uint32_t e = 0; e < EpochCount(stage) && n < out.size(); ++e)
				out[n++] = stage.epochs[e].segment;
		return out;
	}

	/** @brief How many CS stages come before a_segment's stage: those with a lower SegmentId value than this. */
	constexpr std::uint32_t CsStagesBefore(Segment a_segment)
	{
		std::uint32_t count = 0;
		for (const auto& stage : kStageTable) {
			for (std::uint32_t e = 0; e < EpochCount(stage); ++e)
				if (stage.epochs[e].segment == a_segment)
					return count;
			count += stage.owner == Owner::Cs ? 1 : 0;
		}
		return 0;
	}

	/** @brief Epoch::covered of a_segment. */
	constexpr bool CoveredSegment(Segment a_segment)
	{
		for (const auto& stage : kStageTable)
			for (std::uint32_t e = 0; e < EpochCount(stage); ++e)
				if (stage.epochs[e].segment == a_segment)
					return stage.epochs[e].covered;
		return false;
	}

	constexpr bool Valid()
	{
		// The stages are in StageId order, and the CS stages in SegmentId order.
		std::uint32_t cs = 0;
		for (std::uint32_t s = 0; s < kStages; ++s) {
			const auto& stage = kStageTable[s];
			if (static_cast<std::uint32_t>(stage.id) != s)
				return false;
			if ((stage.owner == Owner::Cs) != (stage.segment != SegmentId::Count))
				return false;
			if (stage.owner == Owner::Cs) {
				if (static_cast<std::uint32_t>(stage.segment) != cs++)
					return false;
				const auto steps = StepCount(stage);
				if (steps == 0 || !stage.steps[steps - 1].point)
					return false;
				for (std::uint32_t k = steps; k < kMaxSteps; ++k)
					if (!stage.steps[k].Empty())
						return false;
				// The step that ends the world steps exists, after at least one of them and before the stage's end.
				if (stage.worldUntil != Anchor::Count && (WorldSteps(stage) == 0 || WorldSteps(stage) + 1u >= steps))
					return false;
				// Exactly one epoch, the stage's own.
				if (EpochCount(stage) != 1 || stage.epochs[0].segment != StageSegment(stage.segment))
					return false;
			} else if (StepCount(stage) != 0) {
				return false;
			}
			for (std::uint32_t e = 0; e < EpochCount(stage); ++e)
				if (stage.epochs[e].covered && stage.owner == Owner::Cs)
					return false;
		}
		if (cs != kSegments)
			return false;
		// An anchor a stage holds wholly has no step in any other stage.
		for (std::uint32_t d = 0; d < kSegments; ++d)
			for (std::uint32_t o = 0; o < kSegments; ++o)
				if (o != d && (WholeAnchors(d) & StepAnchors(o)))
					return false;
		// Within a stage, a whole anchor's every step is whole.
		for (std::uint32_t d = 0; d < kSegments; ++d)
			for (const auto& step : CsStage(d).steps)
				if (step.anchor != Anchor::Count && (WholeAnchors(d) >> static_cast<std::uint32_t>(step.anchor) & 1u) && !step.whole)
					return false;
		// The timeline holds every epoch exactly once.
		const auto timeline = Timeline();
		std::size_t epochs = 0;
		for (const auto& stage : kStageTable)
			epochs += EpochCount(stage);
		if (epochs != timeline.size())
			return false;
		for (std::uint32_t value = 0; value < static_cast<std::uint32_t>(Segment::Count); ++value) {
			std::uint32_t seen = 0;
			for (const auto segment : timeline)
				seen += static_cast<std::uint32_t>(segment) == value ? 1 : 0;
			if (seen != 1)
				return false;
		}
		return true;
	}
	static_assert(Valid(), "the recipe table is inconsistent (RecipeTable.h, Valid)");
}
