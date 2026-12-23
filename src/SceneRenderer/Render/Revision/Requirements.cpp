// What the scene's buffer set must hold for a revision made now, computed on the snapshot builder.
// A set is sealed only once it holds every requirement, so a shape made from it never indexes past a buffer.
#include "SceneRenderer/Render/Internal.h"
#include "SceneRenderer/Extensions/DeferredRanges.h"
#include "SceneRenderer/Extensions/FrameRowSets.h"
#include "SceneRenderer/Extensions/ProgramFamilies.h"
#include "SceneRenderer/Extensions/SceneResources.h"
#include "SceneRenderer/Gpu/FrameValues.h"
#include "SceneRenderer/Gpu/PooledBackings.h"
#include "RenderGraph/Fatal.h"

#include <ORGModuleServices/ElasticCapacity.h>

#include <numeric>
#include <OpenRenderGraph/Host/HostAccess.h>

namespace SceneRenderer
{
	namespace
	{
		/** @brief The device's largest sequence count for one indirect draw, or 0 if unknown. */
		std::uint32_t DeviceMaxSequences()
		{
			static const std::uint32_t max = [] {
				::IndirectCommandsFeatureInfo indirect{};
				auto* host = RenderGraphRuntime::Get().Host();
				if (!host || org::host::Device(*host).QueryFeatureInfo(&indirect.header) != rhi::Result::Ok)
					return 0u;
				logger::info("[DCLF] indirect draws: up to {} sequences per call", indirect.maxSequenceCount);
				return indirect.maxSequenceCount;
			}();
			return max;
		}

		/** @brief Fatal. Draws are not split across calls yet, so a range over the limit cannot be drawn. */
		[[noreturn]] void SequenceLimitFailure(const char* a_what, std::uint32_t a_draws, std::uint32_t a_limit)
		{
			::RenderGraph::Fatal("Drawcall Limit Fix", fmt::format("{} needs {} draws in one indirect draw, over the limit of {}", a_what, a_draws, a_limit));
		}

		void CheckSequenceLimits(const char* a_what, std::uint32_t a_draws, bool a_sorted)
		{
			const std::uint32_t device = DeviceMaxSequences();
			if (device && a_draws > device)
				SequenceLimitFailure(a_what, a_draws, device);
			if (a_sorted && a_draws > kSortRankLimit)
				SequenceLimitFailure(a_what, a_draws, kSortRankLimit);
		}

		/**
		 * @brief Fit each pipeline slot's capacity and sum the terrain, forward and refraction ranges from them. Returns the main total.
		 * The routing must match how BuildDrawsCS routes objects by key.
		 */
		std::uint64_t GrowSlotRanges(MainLayout& a_layout, MainLayoutWindows& a_windows, const DrawBoundStore& a_bound, const SceneTables& a_tables,
			org::services::ShrinkWindow::Clock::time_point a_now)
		{
			const auto& shrink = PooledBackings::Shrink();
			constexpr auto kSlotGrowth = org::services::GrowthPolicy::Doubling();
			const auto slots = static_cast<std::uint32_t>(a_tables.pipelines.size());
			// Resize both ways, because the table shrinks when its top slots go.
			if (a_layout.slotCapacity.size() != slots) {
				a_layout.slotCapacity.resize(slots, 0u);
				++a_layout.slotsLayout;
			}
			a_windows.slots.resize(slots);
			std::uint64_t main = 0, forward = 0, refractionDraws = 0;
			std::array<std::uint64_t, kTerrainGroups> terrain{};
			std::array<std::uint64_t, kDeferredRanges> deferred{};
			for (std::uint32_t p = 0; p < slots; ++p) {
				const std::uint32_t flags = a_tables.pipelines[p].rasterFlags;
				const std::uint32_t draws = a_bound.PipelineDraws(p);
				auto& capacity = a_layout.slotCapacity[p];
				const bool refraction = RasterForward(flags) && RasterRefraction(flags);
				if (RasterDecalGroup(flags) || refraction) {
					if (refraction && !RasterDecalGroup(flags))
						refractionDraws += draws;
					// These keys take no room here. The slot may have held a key that did.
					if (std::exchange(capacity, 0u)) {
						a_windows.slots[p] = {};
						++a_layout.slotsLayout;
					}
					continue;
				}
				if (org::services::FitCapacity(capacity, a_windows.slots[p], std::min(draws, 1u << 30), kSlotGrowth, shrink, a_now))
					++a_layout.slotsLayout;
				// A deferred family's key takes room in each deferred range it draws in, and none in the main range.
				if (Extensions::FamilyRules(flags).deferredRanges) {
					const auto deferredDraws = Extensions::DeferredDrawsOf(a_tables.pipelines[p]);
					for (std::uint32_t r = 0; r < kDeferredRanges; ++r)
						if ((deferredDraws.ranges >> r) & 1u)
							deferred[r] += capacity;
				} else if (RasterForward(flags))
					forward += capacity;
				else if (const std::uint32_t group = RasterTerrainGroup(flags))
					terrain[group - 1] += capacity;
				else
					main += capacity;
			}
			for (std::uint32_t g = 0; g < kTerrainGroups; ++g)
				a_layout.terrainCapacity[g] = static_cast<std::uint32_t>(std::min<std::uint64_t>(terrain[g], 1u << 31));
			a_layout.forwardCapacity = static_cast<std::uint32_t>(std::min<std::uint64_t>(forward, 1u << 30));
			for (std::uint32_t r = 0; r < kDeferredRanges; ++r)
				a_layout.deferredCapacity[r] = static_cast<std::uint32_t>(std::min<std::uint64_t>(deferred[r], 1u << 30));
			org::services::FitCapacity(a_layout.refractionCapacity, a_windows.refraction, std::min<std::uint64_t>(refractionDraws, 1u << 30), kSlotGrowth, shrink, a_now);
			return main;
		}
	}

	void IndirectDraws::Impl::RequireSceneTables(GrowthBuild& a_build, SceneBuffers& a_scene, const SceneTables& a_tables)
	{
		auto& buffers = SceneBufferSet::Get();
		const auto& inputs = producer.inputs;
		auto& s = a_scene;
		// Per-object buffers. The payload's own parts are held by the payload, not by this set.
		UnitGroup objects;
		objects.Add(s.visibilityObjectReported);
		// The frame values' per-object rows. Their producer sends only rows below the adopted version and holds the rest back.
		using FV = FrameValueBuffer;
		objects.Add(s.frameValues[std::size_t(FV::Placements)]).Add(s.frameValues[std::size_t(FV::PlacementsLate)]).Add(s.frameValues[std::size_t(FV::Shading)]);
		if (inputs.main)
			objects.Add(inputs.main->visibility).Add(inputs.main->frustum).Add(inputs.main->retests);
		if (inputs.shadow)
			objects.Add(inputs.shadow->visibility).Add(inputs.shadow->casterFirsts);
		objects.Require(a_build, a_tables.objects.size());
		// The palettes: each bone block's current half, then its previous half (PaletteRowsOf).
		UnitGroup palettes;
		palettes.Add(s.frameValues[std::size_t(FV::Palettes)]).Add(s.frameValues[std::size_t(FV::PalettesLate)]);
		palettes.Require(a_build, 2ull * a_tables.BoneCapacity());
		Extensions::RequireSceneResources(a_build, a_tables, s.sceneResources, inputs.resourceInputs);
		// The registered frame row sets. Their producers send only rows below the adopted version.
		{
			const auto pools = Extensions::RegisteredRowSets();
			for (std::size_t i = 0; i < pools.size() && i < s.framePools.size(); ++i) {
				if (!s.framePools[i])
					continue;
				const Api::FrameRowSetRequirements requirements{ a_tables, static_cast<std::uint32_t>(a_tables.objects.size()),
					i < inputs.poolRows.size() ? inputs.poolRows[i] : 0u };
				buffers.Require(a_build, s.framePools[i], std::max<std::uint64_t>(pools[i].require(requirements), 1));
			}
		}
		if (s.visibilityRootReported)
			buffers.Require(a_build, s.visibilityRootReported, Extensions::TableFamilyRows(a_tables.families, Extensions::RootStatesFamily()));
		// Size the event list to the most a frame wanted, because dropped roots append again.
		if (s.visibilityEvents && s.visibilityReadback)
			buffers.Require(a_build, s.visibilityEvents, s.visibilityReadback->list->Wanted());
		for (std::size_t d = 0; d < Extensions::kDrawFamilies; ++d) {
			const auto family = static_cast<Api::DrawFamily>(d);
			const auto& entry = Extensions::DrawFamilyOf(family);
			if (!entry.contribution.faces.lists || !FamilySetUp(s, family))
				continue;
			Api::DrawFamilyLists lists{ s, Extensions::SceneResourceInputsOf(inputs.resourceInputs, entry.contribution.resources) };
			entry.contribution.faces.lists(lists);
			UnitGroup faces;
			for (const auto& view : inputs.views)
				if (view.resources)
					for (const auto& list : view.resources->faceLists[d])
						faces.Add(list);
			faces.Require(a_build, lists.required);
		}
	}

	void IndirectDraws::Impl::RequireMain(GrowthBuild& a_build, Resources& a_resources, RevisionMake& a_make)
	{
		auto& buffers = SceneBufferSet::Get();
		auto& r = a_resources;
		const SceneTables& tables = a_make.tables;
		const auto& drawBound = producer.drawBound;
		std::uint32_t draws = drawBound.Draws();
		auto& layout = producer.mainLayout;
		auto& windows = producer.mainWindows;
		if (!std::exchange(producer.mainLayoutMade, true))
			layout = InitialMainLayout();
		// Capacities grow past the need and shrink after the scene has asked for much less for a while.
		const auto& shrink = PooledBackings::Shrink();
		const auto now = org::services::ShrinkWindow::Clock::now();
		// Grow Z-prepass buckets in powers of two, so the recorded plain draws change only when they grow.
		const auto slots = static_cast<std::uint32_t>(tables.pipelines.size());
		bool moved = layout.zBucketCapacity.size() != slots;
		if (moved)
			layout.zBucketCapacity.resize(slots, 0u);
		windows.zBuckets.resize(slots);
		for (std::uint32_t p = 0; p < slots; ++p) {
			// Keys outside the depth segment draw only in the forward range and have no Z-prepass pipeline.
			if (!Extensions::FamilyRules(tables.pipelines[p].rasterFlags).depthSegment) {
				// The slot may have held a key that had a bucket.
				if (std::exchange(layout.zBucketCapacity[p], 0u)) {
					windows.zBuckets[p] = {};
					moved = true;
				}
				continue;
			}
			if (org::services::FitCapacity(layout.zBucketCapacity[p], windows.zBuckets[p], drawBound.PipelineDraws(p), org::services::GrowthPolicy::Doubling(), shrink, now))
				moved = true;
		}
		if (moved) {
			layout.zBucketFirst.resize(layout.zBucketCapacity.size());
			std::uint64_t first = 0;
			for (std::size_t p = 0; p < layout.zBucketCapacity.size(); ++p) {
				layout.zBucketFirst[p] = static_cast<std::uint32_t>(first);
				first += layout.zBucketCapacity[p];
			}
			draws = static_cast<std::uint32_t>(std::max<std::uint64_t>(draws, std::min<std::uint64_t>(first, UINT32_MAX)));
			++layout.zBucketsLayout;
		} else if (!layout.zBucketFirst.empty()) {
			draws = std::max(draws, layout.zBucketFirst.back() + layout.zBucketCapacity.back());
		}
		// Each terrain group 1 bucket has an equal twin for its near blocks.
		std::uint64_t terrainTwins = 0, terrainSlots = 0;
		for (std::uint32_t p = 0; p < slots; ++p)
			if (RasterTerrainGroup(tables.pipelines[p].rasterFlags) == 1) {
				terrainTwins += layout.zBucketCapacity[p];
				++terrainSlots;
			}
		// The forward range counts twice, once for staging and once for the sorted half.
		const std::uint64_t mainDraws = GrowSlotRanges(layout, windows, drawBound, tables, now);
		const std::uint64_t phaseDraws = (layout.zBucketFirst.empty() ? 0ull : std::uint64_t(layout.zBucketFirst.back()) + layout.zBucketCapacity.back()) + terrainTwins;
		const std::uint64_t terrainRange = std::uint64_t(layout.terrainCapacity[0]) + layout.terrainCapacity[1] + 2ull * layout.forwardCapacity + layout.refractionCapacity +
		                                   std::accumulate(layout.deferredCapacity.begin(), layout.deferredCapacity.end(), std::uint64_t{ 0 });
		draws = static_cast<std::uint32_t>(std::min<std::uint64_t>(std::max<std::uint64_t>({ draws, phaseDraws, terrainRange, mainDraws }), UINT32_MAX));
		layout.buckets = static_cast<std::uint32_t>(layout.zBucketCapacity.size() + terrainSlots);
		UnitGroup{}.Add(r.zBucketCounts[0]).Add(r.zBucketCounts[1]).Require(a_build, layout.buckets);
		ReserveMainLatch(producer.latches.main.cascades, producer.latches.main.shadowVolumes, layout.buckets);
		std::uint32_t decals = 0;
		for (std::uint32_t group = 0; group < kDecalGroups; ++group)
			decals = std::max(decals, tables.rangeCount[group]);
		CheckSequenceLimits("the main pass", draws, true);
		CheckSequenceLimits("a decal group", decals, false);
		const std::uint32_t oldDraws = layout.sequenceDraws, oldDecals = layout.sequenceDecals;
		const bool drawsMoved = org::services::FitCapacity(layout.sequenceDraws, windows.sequenceDraws, draws, org::services::GrowthPolicy::Doubling(64), shrink, now);
		const bool decalsMoved = org::services::FitCapacity(layout.sequenceDecals, windows.sequenceDecals, decals, org::services::GrowthPolicy::Doubling(16), shrink, now);
		if (drawsMoved || decalsMoved)
			logger::info("[DCLF] main sequences: {} draws and {} per decal group {} to {} and {}", oldDraws, oldDecals,
				layout.sequenceDraws < oldDraws || layout.sequenceDecals < oldDecals ? "resized" : "grown", layout.sequenceDraws, layout.sequenceDecals);
		// Must run before the sequences are required, because it sets the decal sub-range count.
		RequireMainClasses(a_build, r, a_make);
		buffers.Require(a_build, r.sequences, SequenceSlots(layout.sequenceDraws, layout.sequenceDecals, layout.decalRanges));
		if (r.sort) {
			buffers.Require(a_build, r.sort->staging, layout.sequenceDraws);
			buffers.Require(a_build, r.sort->ranks, layout.sequenceDraws);
		}
	}

	void IndirectDraws::Impl::RequireMainClasses(GrowthBuild& a_build, Resources& a_resources, RevisionMake& a_make)
	{
		auto& layout = producer.mainLayout;
		auto plan = std::make_shared<SetClassPlan>();
		PlanSetClasses(layout, a_make.lookups, a_make.tables, a_make.indirect, *plan);
		// Doubling keeps a new group and class pair from resizing the decal region every time.
		const std::uint32_t oldRanges = layout.decalRanges;
		if (org::services::FitCapacity(layout.decalRanges, producer.mainWindows.decalRanges, plan->decalRanges, org::services::GrowthPolicy::Doubling(kDecalGroups),
				PooledBackings::Shrink()))
			logger::info("[DCLF] main sequences: {} decal sub-ranges {} to {} ({} decal groups' state classes)", oldRanges, layout.decalRanges < oldRanges ? "shrunk" : "grown",
				layout.decalRanges, plan->decalRanges);
		SceneBufferSet::Get().Require(a_build, a_resources.classCounts, std::max(plan->Words(), 1u));
		const auto& latch = producer.latches.main;
		ReserveMainLatch(latch.cascades, latch.shadowVolumes, latch.buckets, static_cast<std::uint32_t>(plan->classes.size()),
			static_cast<std::uint32_t>(plan->map.size() - kClassHeaderWords));
		a_make.classPlan = std::move(plan);
	}

	void ShadowEngine::RequireShadowSequences(ImplProducer& a_producer, GrowthBuild& a_build)
	{
		const auto& producer = a_producer.producer;
		// A view draws in one mode, so size for the mode that casts the most.
		std::uint64_t casting = 0;
		for (const auto& keys : producer.drawBound.modeKeyDraws) {
			std::uint64_t mode = 0;
			for (const auto& [key, keyDraws] : keys)
				mode += keyDraws;
			casting = std::max(casting, mode);
		}
		const auto draws = static_cast<std::uint32_t>(std::min<std::uint64_t>(casting, UINT32_MAX));
		CheckSequenceLimits("a shadow view", draws, false);
		// Every slot holds the full casting bound, so a view's claims always fit whichever slot it draws in.
		UnitGroup slots;
		if (const auto& slotBuffers = producer.inputs.shadowSlots)
			for (const auto& args : slotBuffers->drawArgs)
				slots.Add(args);
		slots.Require(a_build, draws);
		if (const auto& shadow = producer.inputs.shadow)
			SceneBufferSet::Get().Require(a_build, shadow->casterRows, std::max<std::uint64_t>(producer.drawBound.casterRows, 64u));
	}

	void ShadowEngine::ReserveShadowLatch(ImplProducer& a_producer, GrowthBuild& a_build, ShadowResources& a_shadow, std::uint32_t a_views, std::uint32_t a_keys,
		std::uint32_t a_rasterStates, std::uint32_t a_sunProcesses)
	{
		auto& producer = a_producer.producer;
		auto& latches = producer.latches;
		if (!latches.shadowLaidOut)
			return;
		auto& buffers = SceneBufferSet::Get();
		ShadowLatchLayout layout = latches.shadow;
		const std::uint32_t slots = kFirstShadowViewSlot + a_views;
		const bool newSlots = slots > layout.viewSlots;
		if (newSlots) {
			// Exact, not doubled, because placements are set up once. The render thread makes the buffers below.
			layout.viewSlots = slots;
			logger::info("[DCLF] shadow view slots: {} grown to {}", latches.shadow.viewSlots, layout.viewSlots);
		}
		if (a_keys > layout.keySlots) {
			layout.keySlots = org::services::GrowthPolicy::Doubling().NextAs(layout.keySlots, a_keys);
			logger::info("[DCLF] shadow key slots: {} grown to {}", latches.shadow.keySlots, layout.keySlots);
		}
		// Every epoch rewrites the view blocks whole, so they need no fill.
		buffers.Require(a_build, a_shadow.viewBlocks.buffer, layout.viewSlots);
		UnitGroup counts;
		if (const auto& slotBuffers = producer.inputs.shadowSlots)
			for (const auto& words : slotBuffers->bucketCounts)
				counts.Add(words);
		counts.Require(a_build, layout.keySlots);
		if (a_rasterStates > layout.rasterStates) {
			layout.rasterStates = org::services::GrowthPolicy::Doubling().NextAs(layout.rasterStates, a_rasterStates);
			logger::info("[DCLF] shadow view rasterizer state rows: {} grown to {}", latches.shadow.rasterStates, layout.rasterStates);
		}
		if (a_sunProcesses > layout.sunProcesses) {
			layout.sunProcesses = org::services::GrowthPolicy::Doubling().NextAs(layout.sunProcesses, a_sunProcesses);
			logger::info("[DCLF] sun full-frustum processes: {} grown to {}", latches.shadow.sunProcesses, layout.sunProcesses);
		}
		if (layout == latches.shadow)
			return;
		// A new layout gets a new block at the next seal. Frames in flight keep the old one.
		latches.shadow = layout;
		// The render thread makes the slot buffers and rebuilds the graph. No revision is sealed until that build.
		if (newSlots) {
			std::uint64_t draws = 64;
			if (const auto& slotBuffers = producer.inputs.shadowSlots)
				for (const auto& args : slotBuffers->drawArgs)
					draws = std::max(draws, buffers.Asked(a_build, args));
			a_producer.shadowSlotsSlot.Post(std::make_unique<ShadowSlotsRequest>(
				ShadowSlotsRequest{ layout.viewSlots, static_cast<std::uint32_t>(std::min<std::uint64_t>(draws, UINT32_MAX)), std::max(layout.keySlots, 64u) }));
			producer.buildWantedAfter = producer.inputs.dclfBuilds;
		}
	}

	void IndirectDraws::Impl::RequireView(GrowthBuild& a_build, ViewResources& a_view, std::uint32_t a_slots, std::uint32_t a_buckets, std::uint32_t a_draws,
		std::uint32_t a_classMapWords)
	{
		const auto& traits = *a_view.traits;
		const std::size_t v = ViewIndex(traits.kind);
		if (!producer.latches.viewsLaidOut[v])
			return;
		auto& buffers = SceneBufferSet::Get();
		ViewLatchLayout layout = producer.latches.views[v];
		if (a_slots > layout.slots)
			layout.slots = org::services::GrowthPolicy::Doubling().NextAs(layout.slots, a_slots);
		if (a_buckets > layout.buckets)
			layout.buckets = org::services::GrowthPolicy::Doubling().NextAs(layout.buckets, a_buckets);
		if (a_classMapWords > layout.classMapWords)
			layout.classMapWords = org::services::GrowthPolicy::Doubling(256).NextAs(layout.classMapWords, a_classMapWords);
		if (!(layout == producer.latches.views[v])) {
			// A new layout gets a new block at the next seal. Frames in flight keep the old one.
			producer.latches.views[v] = layout;
			logger::info("[DCLF] {} latch: {} pipeline slots, {} buckets, {} class map words", traits.name, layout.slots, layout.buckets, layout.classMapWords);
		}
		// A two-pass set's second pass counts into a second block per face.
		buffers.Require(a_build, a_view.bucketCounts, layout.phases * traits.faces * layout.buckets);
		buffers.Require(a_build, a_view.sequences, a_draws);
	}

	void IndirectDraws::Impl::RequireLatches(GrowthBuild& a_build)
	{
		const auto& latches = producer.latches;
		const auto& handles = producer.latchHandles;
		if (!handles)
			return;
		// The layout key gives a new layout a new block, so a frame in flight never reads a block laid out anew.
		if (latches.mainLaidOut)
			SceneBufferSet::Require(a_build, handles.main, latches.main.Bytes(), LatchLayoutKey(latches.main));
		// The zeros block is shared by every frame slot and zeroed once when made.
		if (latches.shadowLaidOut) {
			SceneBufferSet::Require(a_build, handles.shadow, latches.shadow.Bytes(), LatchLayoutKey(latches.shadow));
			SceneBufferSet::Require(a_build, handles.shadowZeros, std::max<std::uint32_t>(latches.shadow.keySlots * 4, sizeof(kZeroCounts)), 0);
		}
		for (std::size_t v = 0; v < kViews; ++v) {
			if (!latches.viewsLaidOut[v])
				continue;
			const auto& layout = latches.views[v];
			SceneBufferSet::Require(a_build, handles.views[v], layout.Bytes(), LatchLayoutKey(layout));
			SceneBufferSet::Require(a_build, handles.viewZeros[v], std::max<std::uint32_t>({ layout.buckets * 4, static_cast<std::uint32_t>(sizeof(kZeroCounts)), Api::kMaxViewHzbSlots * 4 }), 0);
		}
	}
}
