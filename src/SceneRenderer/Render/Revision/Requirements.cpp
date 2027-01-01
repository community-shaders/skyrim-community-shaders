// What the scene's buffer set must hold before a revision is sealed, so its shapes never index past a buffer. Snapshot builder.
#include "RenderGraph/Fatal.h"
#include "SceneRenderer/Extensions/DeferredRanges.h"
#include "SceneRenderer/Extensions/FrameRowSets.h"
#include "SceneRenderer/Extensions/ProgramFamilies.h"
#include "SceneRenderer/Extensions/SceneResources.h"
#include "SceneRenderer/Gpu/FrameValueStaging.h"
#include "SceneRenderer/Gpu/FrameValues.h"
#include "SceneRenderer/Gpu/FrameValuesScatter.h"
#include "SceneRenderer/Gpu/PooledBackings.h"
#include "SceneRenderer/Render/Internal.h"
#include "SceneRenderer/Render/Readback/FoliageDemand.h"
#include "SceneRenderer/Render/Resources/TableSizes.h"

#include <OpenRenderGraph/Host/HostAccess.h>
#include <numeric>

namespace SceneRenderer
{
	namespace
	{
		/** @brief For one indirect draw. 0 if unknown. */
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

		/** @brief Draws are not split across calls, so a range over the limit cannot be drawn. */
		void CheckSequenceLimits(const char* a_what, std::uint32_t a_draws)
		{
			const std::uint32_t device = DeviceMaxSequences();
			if (device && a_draws > device)
				::RenderGraph::Fatal("Drawcall Limit Fix", fmt::format("{} needs {} draws in one indirect draw, over the limit of {}", a_what, a_draws, device));
		}

		/** @brief Returns the main total. The routing must match how BuildDrawsCS routes objects by key. */
		std::uint64_t GrowSlotRanges(MainLayout& a_layout, const DrawBoundStore& a_bound, const SceneTables& a_tables)
		{
			const auto slots = static_cast<std::uint32_t>(a_tables.pipelines.size());
			// Both ways, since the table shrinks when its top slots go.
			if (a_layout.slotCapacity.size() != slots) {
				a_layout.slotCapacity.resize(slots, 0u);
				++a_layout.slotsLayout;
			}
			std::uint64_t main = 0, forward = 0, refractionDraws = 0;
			std::array<std::uint64_t, kTerrainGroups> terrain{};
			std::array<std::uint64_t, kDeferredRanges> deferred{};
			// Decals and refraction take no room in the slots' ranges. Refraction has one range, the last.
			std::vector<std::uint32_t> needs(std::size_t(slots) + 1), capacities(a_layout.slotCapacity);
			for (std::uint32_t p = 0; p < slots; ++p) {
				const std::uint32_t flags = a_tables.pipelines[p].rasterFlags;
				const std::uint32_t draws = a_bound.PipelineDraws(p);
				if (RasterDecalGroup(flags))
					capacities[p] = 0;  // the slot may have held a key that took room here
				else if (RasterForward(flags) && RasterRefraction(flags)) {
					refractionDraws += draws;
					capacities[p] = 0;
				} else
					needs[p] = std::min(draws, 1u << 30);
			}
			needs.back() = static_cast<std::uint32_t>(std::min<std::uint64_t>(refractionDraws, 1u << 30));
			capacities.push_back(a_layout.refractionCapacity);
			TableSizes::FitRanges(capacities, needs, org::services::GrowthPolicy::Doubling(), PooledBackings::Shrink());
			a_layout.refractionCapacity = capacities.back();
			capacities.pop_back();
			if (capacities != a_layout.slotCapacity) {
				a_layout.slotCapacity = std::move(capacities);
				++a_layout.slotsLayout;
			}
			for (std::uint32_t p = 0; p < slots; ++p) {
				const std::uint32_t flags = a_tables.pipelines[p].rasterFlags;
				const std::uint32_t capacity = a_layout.slotCapacity[p];
				if (!capacity)
					continue;
				// It takes room in each deferred range it draws in, and none in the main range.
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
			return main;
		}
	}

	void IndirectDraws::Impl::RequireSceneTables(GrowthBuild& a_build, SceneBuffers& a_scene, const SceneTables& a_tables)
	{
		auto& buffers = SceneBufferSet::Get();
		const auto& inputs = producer.inputs;
		auto& s = a_scene;
		// The payload holds its own parts.
		UnitGroup objects;
		objects.Add(s.visibilityObjectReported);
		// The producer sends only rows below the adopted version.
		using FV = FrameValueBuffer;
		objects.Add(s.frameValues[std::size_t(FV::Placements)]).Add(s.frameValues[std::size_t(FV::PlacementsLate)]).Add(s.frameValues[std::size_t(FV::Shading)]);
		if (inputs.main)
			objects.Add(inputs.main->visibility).Add(inputs.main->frustum).Add(inputs.main->retests);
		if (s.foliage) {
			objects.Add(s.foliage->numbers);
			buffers.Require(a_build, s.foliage->posed, s.foliage->demand->Groups());
		}
		if (inputs.shadow)
			objects.Add(inputs.shadow->casterFirsts);
		objects.Require(a_build, a_tables.objects.size());
		// Each bone block's current half, then its previous half (PaletteRowsOf).
		UnitGroup palettes;
		palettes.Add(s.frameValues[std::size_t(FV::Palettes)]).Add(s.frameValues[std::size_t(FV::PalettesLate)]);
		palettes.Require(a_build, 2ull * a_tables.BoneCapacity());
		Extensions::RequireSceneResources(a_build, a_tables, s.sceneResources, inputs.resourceInputs);
		const auto pools = Extensions::RegisteredRowSets();
		for (std::size_t i = 0; i < pools.size() && i < s.framePools.size(); ++i) {
			if (!s.framePools[i])
				continue;
			const Api::FrameRowSetRequirements requirements{ a_tables, static_cast<std::uint32_t>(a_tables.objects.size()),
				i < inputs.poolRows.size() ? inputs.poolRows[i] : 0u };
			buffers.Require(a_build, s.framePools[i], std::max<std::uint64_t>(pools[i].require(requirements), 1));
		}
		// After every row buffer. An upload may send each of them whole, as large as this seal's growth makes it.
		std::uint64_t staging = FrameValuesScatter::TableAt(s.frameValues.size() + s.framePools.size());
		const auto stage = [&](const Versioned& a_buffer, std::size_t a_at) {
			if (a_buffer && FrameValues::Scattered(a_at))
				staging += FrameValuesScatter::MostBytes(buffers.BytesAfter(a_build, a_buffer));
		};
		for (std::size_t i = 0; i < s.frameValues.size(); ++i)
			stage(s.frameValues[i], i);
		for (std::size_t i = 0; i < s.framePools.size(); ++i)
			stage(s.framePools[i], s.frameValues.size() + i);
		buffers.Require(a_build, s.frameStaging, (staging + FrameValueStaging::kUnitBytes - 1) / FrameValueStaging::kUnitBytes);
		if (s.visibilityRootReported)
			buffers.Require(a_build, s.visibilityRootReported, Extensions::TableFamilyRows(a_tables.families, Api::RootStatesFamily()));
		// The most a frame wanted, since dropped roots append again.
		if (s.visibilityEvents && s.visibilityReadback)
			buffers.Require(a_build, s.visibilityEvents, s.visibilityReadback->list->Wanted());
		for (std::size_t d = 0; d < Extensions::kDrawFamilies; ++d) {
			const auto family = static_cast<Api::DrawFamily>(d);
			const auto& entry = Extensions::DrawFamilyOf(family);
			if (!entry.faces.lists || !FamilySetUp(s, family))
				continue;
			Api::DrawFamilyLists lists{ s, Extensions::SceneResourceInputsOf(inputs.resourceInputs, entry.resources) };
			entry.faces.lists(lists);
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
		const auto& shrink = PooledBackings::Shrink();
		// In powers of two, so the recorded plain draws change only when the buckets grow.
		const auto slots = static_cast<std::uint32_t>(tables.pipelines.size());
		bool moved = layout.zBucketCapacity.size() != slots;
		if (moved)
			layout.zBucketCapacity.resize(slots, 0u);
		std::vector<std::uint32_t> needs(slots);
		for (std::uint32_t p = 0; p < slots; ++p) {
			if (Extensions::FamilyRules(tables.pipelines[p].rasterFlags).depthSegment)
				needs[p] = drawBound.PipelineDraws(p);
			else
				moved |= std::exchange(layout.zBucketCapacity[p], 0u) != 0;  // the slot may have held a key that had a bucket
		}
		moved |= TableSizes::FitRanges(layout.zBucketCapacity, needs, org::services::GrowthPolicy::Doubling(), shrink);
		if (moved)
			++layout.zBucketsLayout;
		// Each terrain group 1 bucket has a twin for its near blocks.
		std::uint64_t phaseDraws = 0, terrainSlots = 0;
		for (std::uint32_t p = 0; p < slots; ++p) {
			const bool twin = RasterTerrainGroup(tables.pipelines[p].rasterFlags) == 1;
			phaseDraws += std::uint64_t(layout.zBucketCapacity[p]) * (twin ? 2 : 1);
			terrainSlots += twin;
		}
		const std::uint64_t mainDraws = GrowSlotRanges(layout, drawBound, tables);
		const std::uint64_t terrainRange = std::uint64_t(layout.terrainCapacity[0]) + layout.terrainCapacity[1] +
		                                   std::accumulate(layout.deferredCapacity.begin(), layout.deferredCapacity.end(), std::uint64_t{ 0 });
		draws = static_cast<std::uint32_t>(std::min<std::uint64_t>(std::max<std::uint64_t>({ draws, phaseDraws, terrainRange, mainDraws }), UINT32_MAX));
		layout.buckets = static_cast<std::uint32_t>(layout.zBucketCapacity.size() + terrainSlots);
		UnitGroup{}.Add(r.zBucketCounts[0]).Add(r.zBucketCounts[1]).Require(a_build, layout.buckets);
		ReserveMainLatch(producer.latches.main.cascades, producer.latches.main.shadowVolumes, layout.buckets);
		std::uint32_t decals = 0;
		for (std::uint32_t group = 0; group < kDecalGroups; ++group)
			decals = std::max(decals, tables.rangeCount[group]);
		CheckSequenceLimits("the main pass", draws);
		CheckSequenceLimits("a decal group", decals);
		const std::uint32_t oldDraws = layout.sequenceDraws, oldDecals = layout.sequenceDecals;
		const bool drawsMoved = TableSizes::FitOne(layout.sequenceDraws, std::max(draws, 1u), org::services::GrowthPolicy::Doubling(64), shrink);
		const bool decalsMoved = TableSizes::FitOne(layout.sequenceDecals, std::max(decals, 1u), org::services::GrowthPolicy::Doubling(16), shrink);
		if (drawsMoved || decalsMoved)
			logger::info("[DCLF] main sequences: {} draws and {} per decal group {} to {} and {}", oldDraws, oldDecals,
				layout.sequenceDraws < oldDraws || layout.sequenceDecals < oldDecals ? "resized" : "grown", layout.sequenceDraws, layout.sequenceDecals);
		// First, since it sets the decal sub-range count.
		RequireMainClasses(a_build, r, a_make);
		buffers.Require(a_build, r.sequences, SequenceSlots(layout.sequenceDraws, layout.sequenceDecals, layout.decalRanges));
	}

	void IndirectDraws::Impl::RequireMainClasses(GrowthBuild& a_build, Resources& a_resources, RevisionMake& a_make)
	{
		auto& layout = producer.mainLayout;
		auto plan = std::make_shared<PlainBucketPlan>();
		PlanPlainBuckets(layout, a_make.lookups, a_make.tables, a_make.indirect, *plan);
		// Doubling, so a new decal bucket does not resize the decal region every time.
		const std::uint32_t oldRanges = layout.decalRanges;
		if (TableSizes::FitOne(layout.decalRanges, std::max<std::uint64_t>(plan->decalRanges, 1), org::services::GrowthPolicy::Doubling(kDecalGroups), PooledBackings::Shrink()))
			logger::info("[DCLF] main sequences: {} decal sub-ranges {} to {} ({} used)", oldRanges, layout.decalRanges < oldRanges ? "shrunk" : "grown", layout.decalRanges,
				plan->decalRanges);
		SceneBufferSet::Get().Require(a_build, a_resources.plainCounts, std::max(plan->Words(), 1u));
		const auto& latch = producer.latches.main;
		ReserveMainLatch(latch.cascades, latch.shadowVolumes, latch.buckets, static_cast<std::uint32_t>(plan->map.size() - kPlainMapHeaderWords));
		a_make.plainPlan = std::move(plan);
	}

	void ShadowEngine::RequireShadowSequences(ImplProducer& a_producer, GrowthBuild& a_build)
	{
		const auto& producer = a_producer.producer;
		// A view draws in one mode.
		std::uint64_t casting = 0;
		for (const auto& keys : producer.drawBound.modeKeyDraws) {
			std::uint64_t mode = 0;
			for (const auto& [key, keyDraws] : keys)
				mode += keyDraws;
			casting = std::max(casting, mode);
		}
		const auto draws = static_cast<std::uint32_t>(std::min<std::uint64_t>(casting, UINT32_MAX));
		CheckSequenceLimits("a shadow view", draws);
		// Every slot holds the full casting bound, so a view fits whichever slot it draws in.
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
			// Not doubled, since placements are set up once.
			layout.viewSlots = slots;
			logger::info("[DCLF] shadow view slots: {} grown to {}", latches.shadow.viewSlots, layout.viewSlots);
		}
		GrowTo(layout.keySlots, a_keys, "shadow key slots");
		// Every epoch rewrites them whole, so they need no fill.
		buffers.Require(a_build, a_shadow.viewBlocks.buffer, layout.viewSlots);
		UnitGroup counts;
		if (const auto& slotBuffers = producer.inputs.shadowSlots)
			for (const auto& words : slotBuffers->bucketCounts)
				counts.Add(words);
		counts.Require(a_build, layout.keySlots);
		GrowTo(layout.rasterStates, a_rasterStates, "shadow view rasterizer state rows");
		GrowTo(layout.sunProcesses, a_sunProcesses, "sun full-frustum processes");
		if (layout == latches.shadow)
			return;
		latches.shadow = layout;
		// No revision is sealed until the render thread has made the slot buffers and rebuilt the graph.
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

	void IndirectDraws::Impl::RequireView(GrowthBuild& a_build, ViewResources& a_view, std::uint32_t a_slots, std::uint32_t a_buckets, std::uint32_t a_draws)
	{
		const auto& traits = *a_view.traits;
		const std::size_t v = ViewIndex(traits.kind);
		if (!producer.latches.viewsLaidOut[v])
			return;
		auto& buffers = SceneBufferSet::Get();
		ViewLatchLayout& layout = producer.latches.views[v];
		GrowTo(layout.slots, a_slots, fmt::format("{} latch pipeline slots", traits.name));
		GrowTo(layout.buckets, a_buckets, fmt::format("{} latch buckets", traits.name));
		if (TakesShadowVolumes(traits))
			layout.shadowVolumes = std::max(layout.shadowVolumes, producer.latches.main.shadowVolumes);
		buffers.Require(a_build, a_view.bucketCounts, traits.faces * layout.buckets);
		buffers.Require(a_build, a_view.sequences, a_draws);
	}

	void IndirectDraws::Impl::RequireLatches(GrowthBuild& a_build)
	{
		const auto& latches = producer.latches;
		const auto& handles = producer.latchHandles;
		// A new layout gets a new block, so a frame in flight never reads one laid out anew.
		SceneBufferSet::Require(a_build, handles.main, latches.main.Bytes(), LatchLayoutKey(latches.main));
		// Shared by every frame slot and zeroed once.
		if (latches.shadowLaidOut) {
			SceneBufferSet::Require(a_build, handles.shadow, latches.shadow.Bytes(), LatchLayoutKey(latches.shadow));
			SceneBufferSet::Require(a_build, handles.shadowZeros, std::max<std::uint32_t>(latches.shadow.keySlots * 4, sizeof(kZeroCounts)), 0);
		}
		for (std::size_t v = 0; v < kViews; ++v) {
			if (!latches.viewsLaidOut[v])
				continue;
			const auto& layout = latches.views[v];
			SceneBufferSet::Require(a_build, handles.views[v], layout.Bytes(), LatchLayoutKey(layout));
			SceneBufferSet::Require(a_build, handles.viewZeros[v], std::max<std::uint32_t>({ layout.buckets * 4, static_cast<std::uint32_t>(sizeof(kZeroCounts)), Api::kMaxViewFaces * 4 }), 0);
		}
	}
}
