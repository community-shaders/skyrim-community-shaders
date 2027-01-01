// The shadow engine as a revision participant, on the snapshot builder. PostInputs and UpdateAheadInputs run on the render thread.

#include "SceneRenderer/Render/FrameDriver.h"
#include "SceneRenderer/Render/Internal.h"
#include "Utils/Zones.h"

namespace SceneRenderer
{
	void ShadowEngine::RequireSequences(RevisionMake& a_make, GrowthBuild& a_build)
	{
		auto& producer = a_make.producer.producer;
		const auto& inputs = producer.inputs;
		const auto& latches = producer.latches;
		auto& scratch = revisionScratch;
		scratch.latched.clear();
		scratch.indirect = a_make.catalog ? GetShadowIndirectState(*a_make.catalog, a_make.catalog->shadowFormat) : ShadowIndirectState{};
		{
			auto& layouts = producer.occlusionLayouts;
			layouts = inputs.occlusionLayouts;
			std::erase_if(layouts, [](const ShadowViewLayout& a_layout) { return !Extensions::OcclusionOn(OcclusionOfMode(a_layout.modeIndex)); });
		}
		// Each recent set of drawn views gets its own variant.
		if (const auto active = inputs.shadowActiveViews; active != 0) {
			auto& recent = producer.recentActiveViews;
			if (recent.empty() || recent.front() != active) {
				std::erase(recent, active);
				recent.insert(recent.begin(), active);
				if (recent.size() > kRecentActiveViews)
					recent.resize(kRecentActiveViews);
			}
		}
		const auto& shadowState = inputs.shadow;
		if (shadowState && scratch.indirect.valid) {
			RequireShadowSequences(a_make.producer, a_build);
			// For every view, key slot, registered state and sun process the epoch could name.
			const std::size_t keys = a_make.lookups.shadowSlotKeys.size() + a_make.tables.ShadowKeyCount();
			const auto views = static_cast<std::uint32_t>(inputs.shadowPlacements.size());
			ReserveShadowLatch(a_make.producer, a_build, *shadowState, views, static_cast<std::uint32_t>(keys), inputs.shadowRasterStates,
				std::max(views, latches.shadow.sunProcesses));
		}
	}

	void ShadowEngine::RequireLatched(RevisionMake& a_make, GrowthBuild& a_build)
	{
		const auto& producer = a_make.producer.producer;
		auto& scratch = revisionScratch;
		if (const auto& shadowState = producer.inputs.shadow; shadowState && scratch.indirect.valid) {
			scratch.latched = ShadowLatchedLayout(*shadowState);
			RequireLatchedBlock(a_build, producer.latchHandles.shadowLatched, scratch.latched);
		}
	}

	void ShadowEngine::NoteSealed(RevisionMake& a_make)
	{
		// Only when the casting bound outgrows the shapes, not on every bound change.
		auto& owner = a_make.producer;
		const auto& producer = owner.producer;
		if (producer.drawBound.shadowVersion != owner.shadowBoundChecked) {
			owner.shadowBoundChecked = producer.drawBound.shadowVersion;
			if (!ShadowShapesHold(owner, ShadowBoundsOf(producer.drawBound, a_make.lookups)))
				++owner.shadowBoundOutgrown;
		}
	}

	void ShadowEngine::MixShapesKey(const RevisionMake& a_make, Draws::ShapesKeyMixer& a_mixer) const
	{
		auto mix = [&a_mixer](std::uint64_t a_value) { a_mixer.Mix(a_value); };
		auto ptr = [&a_mixer](const void* a_pointer) { a_mixer.Ptr(a_pointer); };
		auto raw = [&a_mixer]<class T>(const T& a_value) { a_mixer.Raw(a_value); };
		const auto& owner = a_make.producer;
		const auto& producer = owner.producer;
		const auto& inputs = producer.inputs;
		const auto& latches = producer.latches;
		a_mixer.Fields(revisionScratch.indirect);
		if (const auto& s = inputs.shadow) {
			ptr(s.get());
			raw(latches.shadow);
			ptr(s->latchedTargets.load(std::memory_order_acquire).get());
			mix(inputs.shadowSlots ? inputs.shadowSlots->drawArgs.size() : 0);
		}
		for (const auto& view : inputs.shadowPlacements)
			raw(view);
		mix(producer.occlusionLayouts.size());
		for (const auto& view : producer.occlusionLayouts)
			raw(view);
		mix(producer.recentActiveViews.size());
		for (const auto active : producer.recentActiveViews)
			mix(active);
		mix(owner.shadowBoundOutgrown);
	}

	void ShadowEngine::MakeShapes(RevisionMake& a_make, const NamedVersions& a_sealed, const MainLayout&)
	{
		MakeShadowShapes(a_make.producer, a_sealed, revisionScratch.indirect, a_make.lookups, revisionScratch.latched);
	}

	void ShadowEngine::MakeShadowShapes(ImplProducer& a_producer, const NamedVersions& a_sealed, const ShadowIndirectState& a_indirect, const Lookups& a_lookups,
		const std::vector<LatchedCopy>& a_latched)
	{
		auto& producer = a_producer.producer;
		const auto& inputs = producer.inputs;
		auto& made = producer.made;
		const auto& handles = producer.latchHandles;
		const auto& latches = producer.latches;
		const auto& shadowState = inputs.shadow;
		const auto& shadowIndirect = a_indirect;
		const auto& lookups = a_lookups;
		const rhi::DescriptorHeapHandle resourceHeap = inputs.resourceHeap, samplerHeap = inputs.samplerHeap;
		auto previousShadow = std::exchange(made.shadow, {});
		const std::size_t shadowSlotCount = inputs.shadowSlots ? inputs.shadowSlots->drawArgs.size() : 0;
		if ((inputs.shadowPlacements.empty() && producer.occlusionLayouts.empty()) || !shadowState || !shadowIndirect.valid)
			return;
		ShadowCapacity capacity;
		{
			UnitGroup sequences, counts;
			if (const auto& slotBuffers = inputs.shadowSlots) {
				for (const auto& buffer : slotBuffers->drawArgs)
					sequences.Add(buffer);
				for (const auto& buffer : slotBuffers->bucketCounts)
					counts.Add(buffer);
			}
			capacity.sequenceDraws = static_cast<std::uint32_t>(std::min<std::uint64_t>(sequences.Units(a_sealed), UINT32_MAX));
			capacity.bucketCountWords = static_cast<std::uint32_t>(std::min<std::uint64_t>(counts.Units(a_sealed), UINT32_MAX));
			capacity.viewSlots = static_cast<std::uint32_t>(std::min<std::uint64_t>(a_sealed.Of(shadowState->viewBlocks.buffer).units, UINT32_MAX));
		}
		const std::uint64_t viewBlocks = a_sealed.Of(shadowState->viewBlocks.buffer).deviceAddress;
		// Draws look them up by key slot, not by bucket.
		auto slotLayouts = std::make_shared<std::vector<ShadowSlotEntry>>();
		slotLayouts->reserve(lookups.shadowSlotKeys.size());
		for (const auto& key : lookups.shadowSlotKeys)
			slotLayouts->push_back({ key.vertexLayout, key.technique | kShadowSlotTechniqueKnown, 0 });
		// An occlusion map whose slot does not exist yet is left out. Every placement is required.
		std::vector<ShadowViewLayout> layouts = inputs.shadowPlacements;
		if (std::any_of(layouts.begin(), layouts.end(), [&](const auto& a_view) { return a_view.slot >= shadowSlotCount || a_view.slot >= capacity.viewSlots; }))
			return;
		for (const auto& map : producer.occlusionLayouts)
			if (map.slot < shadowSlotCount && map.slot < capacity.viewSlots)
				layouts.push_back(map);
		// From the scene's casting bound, not a payload, so the shapes don't change every frame.
		ShadowShapeInputs in;
		in.bounds = ShadowBoundsOf(producer.drawBound, lookups);
		in.resourceHeap = resourceHeap;
		in.samplerHeap = samplerHeap;
		in.indirect = shadowIndirect;
		for (const auto& layout : layouts)
			in.rows.push_back(ShadowRowBuckets(producer.rowBuckets, layout.modeIndex, layout.rasterState, lookups, shadowIndirect));
		in.views = layouts;
		in.capacity = capacity;
		in.viewBlocks = viewBlocks;
		in.latch = a_sealed.Latch(handles.shadow);
		in.latchLayout = latches.shadow;
		in.slotLayouts = slotLayouts;
		in.zeros = a_sealed.Latch(handles.shadowZeros);
		for (const auto& candidate : previousShadow)
			if (candidate && LayoutOf(*candidate) == layouts)
				in.previous = candidate;
		in.latched.copies = a_latched;
		if (!in.latched.copies.empty())
			in.latched.latch = a_sealed.Latch(handles.shadowLatched);
		made.shadow.push_back(MakeShadowShape(*shadowState, in));
		// The full shape, recording only a recent set of views, such as an interior frame without the maps.
		const auto full = made.shadow.back();
		const std::uint64_t all = full->views.size() >= 64 ? ~0ull : ((1ull << full->views.size()) - 1);
		const std::size_t first = made.shadow.size();
		const auto record = [&](std::uint64_t a_views) {
			if (a_views == all || a_views == 0 ||
				std::any_of(made.shadow.begin() + first, made.shadow.end(), [&](const auto& a_made) { return a_made->activeViews == a_views; }))
				return;
			auto variant = std::make_shared<ShadowFrame>(*full);
			variant->activeViews = a_views;
			made.shadow.push_back(std::move(variant));
		};
		for (const auto active : producer.recentActiveViews)
			record(active & all);
	}

	bool ShadowEngine::ShadowShapesHold(const ImplProducer& a_producer, const ShadowBounds& a_bounds)
	{
		const auto& producer = a_producer.producer;
		const auto& shadowState = producer.inputs.shadow;
		if (!shadowState)
			return true;
		std::vector<std::uint64_t> need;
		for (const auto& shape : producer.made.shadow) {
			if (!shape || !shape->rows)
				continue;
			for (std::size_t v = 0; v < shape->views.size() && v < shape->rows->size(); ++v) {
				const auto& view = shape->views[v];
				const auto& row = (*shape->rows)[v];
				if (view.modeIndex >= kShadowModeCount || a_bounds.modeDraws[view.modeIndex] > view.capacity)
					return false;
				const auto& draws = a_bounds.keySlotDraws[view.modeIndex];
				need.assign(view.buckets.size(), 0);
				for (std::size_t k = 0; k < row.bucketOfSlot.size() && k < draws.size(); ++k)
					if (const auto bucket = row.bucketOfSlot[k]; bucket != Lookups::kNone && bucket < need.size())
						need[bucket] += draws[k];
				for (std::size_t b = 0; b < need.size(); ++b)
					if (need[b] > view.buckets[b].capacity)
						return false;
			}
		}
		return true;
	}

	void ShadowEngine::PostInputs(RevisionInputs& a_next)
	{
		a_next.shadow = shadow;
		auto& drawPipelines = DrawPipelines::Get();
		a_next.shadowRasterStates = drawPipelines.ShadowRasterStateCount();
		a_next.occlusionLayouts = OcclusionLayouts();
		a_next.shadowPlacements = shadowPlacements;
		a_next.shadowActiveViews = lastActiveViews;
		a_next.shadowSlots = SlotBuffers();
	}

	std::shared_ptr<const ShadowSlotBuffers> ShadowEngine::SlotBuffers()
	{
		if (!shadow)
			return nullptr;
		if (!postedShadowSlots || !SameShadowSlotBuffers(*postedShadowSlots, *shadow))
			postedShadowSlots = std::make_shared<const ShadowSlotBuffers>(MakeShadowSlotBuffers(*shadow));
		return postedShadowSlots;
	}

	void ShadowEngine::UpdateAheadInputs(AheadInputs& a_inputs)
	{
		a_inputs.shadow = shadow && lastShadow.known;
		a_inputs.shadowModes = lastShadow.modes;
		a_inputs.shadowRasterStates = lastShadow.rasterStates;
	}

	void ShadowEngine::BuildPayloadShared(const AheadBuild& a_build)
	{
		if (!a_build.shadow)
			return;
		const auto oldest = [](PayloadPart a_part) { return PayloadPools::OldestContentEpoch(a_part).value_or(~std::uint64_t{ 0 }); };
		auto& a = aheadShadow;
		auto& in = a.in;
		in.modeUsed = a_build.inputs.shadowModes;
		in.modeRasterStates = a_build.inputs.shadowRasterStates;
		in.addresses = *a_build.shadow;
		const std::uint64_t flip = postedTextureFlip.load(std::memory_order_relaxed);
		in.textureBuffer = static_cast<std::uint32_t>(flip & 1);
		in.textureFlips = flip >> 1;
		in.tablesGeneration = a_build.generation;
		in.materialRowsOldestContentEpoch = oldest(PayloadPart::ShadowRows);
		in.inputsOldestContentEpoch = oldest(PayloadPart::Inputs);
		a.payload = AcquireShadowPayload();
		a.publication = &a_build.out;
		a.frame = a_build.frame;
		BuildShadowPayloadShared(in, a_build.tables, a_build.lookups, *a.payload, a_build.out.streams, shadowKept, a.split);
	}

	void ShadowEngine::BuildPayload(const AheadBuild& a_build)
	{
		if (!a_build.shadow)
			return;
		const auto& tables = a_build.tables;
		auto& a = aheadShadow;
		{
			DCLF_ZONE("CS.DCLF.BuildShadowPayload");
			// The region half writes into the finished main region.
			if (!a.split.pending || a.publication != &a_build.out || a.frame != a_build.frame)
				BuildPayloadShared(a_build);
			BuildShadowPayloadRegion(a.in, tables, a_build.lookups, *a.payload, shadowKept, a_build.mainRegion, a.split);
		}
		a.publication = nullptr;
		auto payload = std::move(a.payload);
		// Epochs may keep the payload longer than the publication.
		payload->streams.reset();
		a_build.out.shadow = std::move(payload);
	}
}
