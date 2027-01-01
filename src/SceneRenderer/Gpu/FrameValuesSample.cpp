// The frame values' sampling job, on the preparation pool.

#include "SceneRenderer/Gpu/FrameValuesImpl.h"

namespace SceneRenderer
{
	namespace
	{
		/** @brief A row without a scene record keeps its last values. A new row gets an unbounded sun entry, no fade node and no forward sort. */
		void KeptOtherHalf(const BindlessPlacement* a_last, const BindlessPlacement* a_lastLayer, ScenePublish::OtherHalf& a_out)
		{
			if (a_last)
				std::memcpy(a_out.half, a_last->sunEntry, sizeof(a_out.half));
			else {
				std::fill(std::begin(a_out.half), std::end(a_out.half), 0.0f);
				a_out.half[3] = std::numeric_limits<float>::max();
				a_out.half[7] = -1.0f;
			}
			if (a_lastLayer)
				std::memcpy(a_out.layerFade, a_lastLayer->lodFadeNode, sizeof(a_out.layerFade));
			else {
				std::fill(std::begin(a_out.layerFade), std::end(a_out.layerFade), 0.0f);
				a_out.layerFade[3] = -1.0f;
			}
		}

		/** @brief A row without one is a miss, unless a detach took its geometry or listed root out of the world (its plan names them a little longer). */
		bool ComposeRow(const ScenePublish::SceneTable& a_table, const Plan::Item& a_item, const void* a_listedRoot, ScenePublish::ReadKind a_kind, const char* a_where, ScenePublish::OtherHalf& a_out)
		{
			const auto* geometry = a_item.geometry.get();
			const auto state = a_table.Compose(geometry, a_listedRoot, a_item.layerSlot != kNoObjectSlot, a_out);
			const bool composed = state == ScenePublish::ChainState::Known;
			if (!composed)
				ScenePublish::NoteMissing(a_kind);
			if (state == ScenePublish::ChainState::Unknown)
				Engine::LiveReads::NoteMiss(Engine::LiveReads::Miss::OtherHalf, geometry,
					[&] { return Engine::LiveReads::Describe(geometry, a_where) + "; " + a_table.ExplainCompose(geometry, a_listedRoot); });
			return composed;
		}

		/** @brief No view draws the row. Goes after whatever writes the row's bound. */
		void HideRow(BindlessPlacement& a_row) { a_row.bound[3] = kHiddenBoundRadius; }

		void ApplyOtherHalf(const ScenePublish::OtherHalf& a_record, bool a_layer, BindlessPlacement& a_row, BindlessPlacement& a_layerRow)
		{
			std::memcpy(a_row.sunEntry, a_record.half, sizeof(a_record.half));
			if (a_layer) {
				a_layerRow = a_row;
				std::memcpy(a_layerRow.lodFadeNode, a_record.layerFade, sizeof(a_record.layerFade));
			}
		}

		/** @brief The transform half from an actor's or object's record or a placement, the other half from a_scene. */
		void ItemFromRecords(const Plan::Item& a_item, const float (&a_transform)[28], const ScenePublish::OtherHalf& a_scene, BindlessPlacement& a_row, BindlessPlacement& a_layer)
		{
			static_assert(sizeof(a_transform) == offsetof(BindlessPlacement, sunEntry));
			std::memcpy(&a_row, a_transform, sizeof(a_transform));
			ApplyOtherHalf(a_scene, a_item.layerSlot != kNoObjectSlot, a_row, a_layer);
		}

		/**
		 * @brief The transform half from the slot's last row, or zeros for a new block: for an item with no placement yet, and for a class item,
		 * whose class places it from its own snapshot (FinishDeferred).
		 */
		void ItemFromLast(const Plan::Item& a_item, const BindlessPlacement* a_last, const ScenePublish::OtherHalf& a_scene, BindlessPlacement& a_row, BindlessPlacement& a_layer)
		{
			a_row = a_last ? *a_last : BindlessPlacement{};
			ApplyOtherHalf(a_scene, a_item.layerSlot != kNoObjectSlot, a_row, a_layer);
		}

		/** @brief Never shrinks. */
		template <class T>
		void Grow(std::vector<T>& a_list, std::size_t a_size, const std::type_identity_t<T>& a_value = {})
		{
			if (a_list.size() < a_size)
				a_list.resize(a_size, a_value);
		}

		/** @brief As many as the skeleton rows, whose table shrinks too. The memory past them is given back. */
		template <class T>
		void Fit(std::vector<T>& a_list, std::size_t a_size)
		{
			if (a_list.size() == a_size)
				return;
			const bool shrinks = a_size < a_list.size();
			a_list.resize(a_size);
			if (shrinks)
				a_list.shrink_to_fit();
		}
	}

	void FrameValues::Impl::RunSample(Job& a_job)
	{
		DCLF_ZONE("CS.DCLF.FrameValues.SampleJob");
		pendingFieldValues.insert(pendingFieldValues.end(), a_job.fieldValues.begin(), a_job.fieldValues.end());
		// Game-side pools' builds open at the floors the last upload opened its builds at.
		for (std::size_t i = 0; i < a_job.registered.size(); ++i)
			a_job.registered[i].oldestContentEpoch = registered[i].sampleFloor;
		try {
			Sample(a_job);
		} catch (const std::exception& e) {
			// Half a sample is not a state to go on from: movers that were due are not asked for again.
			::RenderGraph::Fatal("Drawcall Limit Fix", fmt::format("frame values' sampling {} failed: {}", a_job.seq, e.what()));
		}
		NoteSampleDone(a_job.seq);
		StageSampled(a_job.seq, a_job.times);
		if (staged.size() > kMaxStaged) {
			OpenDrawnBuilds(drawnFloors);
			ApplyStaged(staged[staged.size() - kMaxStaged - 1]->seq);
		}
		chain.End();
	}

	void FrameValues::Impl::MarkDue(const Job& a_job)
	{
		DCLF_ZONE("CS.DCLF.FrameValues.Due");
		for (const auto m : dueMovers)
			moverDue[m] = 0;
		for (const auto r : dueRoots)
			rootDue[r] = 0;
		dueMovers.clear();
		dueRoots.clear();
		ApplyPlans(a_job);
		const auto markKey = [&](const void* a_key) {
			// A non-mover moved in place.
			if (const auto written = writtenKeys.find(a_key); written != writtenKeys.end())
				for (const auto slot : written->second)
					if (const auto at = writtenSlots.find(slot); at != writtenSlots.end() && !std::exchange(at->second.due, true))
						dueWritten.push_back(slot);
			const auto it = keyIndex.find(a_key);
			if (it == keyIndex.end())
				return;
			for (const auto m : it->second.movers)
				MarkMover(m);
			for (const auto r : it->second.roots)
				MarkRoot(r);
		};
		// The records and the table say what moved, not the write hooks: a write may come after both, and a row sampled for it would take the old
		// value and not come due again.
		// A step seals the records after the writers' keys were drained, so a record the job has not seen makes its actor's movers due.
		if (const auto* actors = WriterPublish::ReadActors(a_job.sim.get()); actors && a_job.sim->version != actorsVersionSeen) {
			actorsVersionSeen = a_job.sim->version;
			if (actorSeqSeen.size() > 4 * actors->actors->size() + 64)
				actorSeqSeen.clear();
			actors->ForEach([&](const void* a_actor, const WriterPublish::ActorRecord& a_record) {
				if (auto& seen = actorSeqSeen[a_actor]; seen != a_record.seq) {
					seen = a_record.seq;
					markKey(a_actor);
				}
			});
		}
		// The same for other movers. A table lists what changed since the one before it. After a missed one everything comes due once.
		if (const auto* objects = WriterPublish::ReadObjects(a_job.sim.get()); objects && objects->version != objectsVersionSeen) {
			const bool all = objects->after != objectsVersionSeen;
			if (all)
				objects->ForEach(markKey);
			else
				for (const auto* geometry : *objects->changed)
					markKey(geometry);
			objectsVersionSeen = objects->version;
		}
		// The same for what the rows read of the scene. A geometry with an actor's or object's row is due by its record, unless its palette comes from
		// its placement: an object's record has none, and does not change while only the bones move (a hung fish).
		ScenePublish::SinceSeen(
			a_job.scene->number, sceneSeen, *a_job.scene,
			[&](const ScenePublish::SceneTable& a_table) {
				for (const void* key : *a_table.changed)
					markKey(key);
				const auto* actors = WriterPublish::ReadActors(a_job.sim.get());
				const auto* objects = WriterPublish::ReadObjects(a_job.sim.get());
				for (const void* geometry : *a_table.placed) {
					const ScenePublish::Placement* placement = nullptr;
					(void)a_table.PlacementOf(geometry, placement);
					const bool skinned = placement && placement->palette;
					const auto* key = static_cast<const RE::BSGeometry*>(geometry);  // lifetime-ok: a key to look up
					const auto* published = actors ? actors->Find(key) : nullptr;
					const bool byActor = published && published->rows && (published->paletteRows || !skinned);
					if (!byActor && (skinned || !(objects && objects->Find(key))))
						markKey(geometry);
				}
			},
			[&] {
				for (std::uint32_t m = 0; m < keptMovers.size(); ++m)
					MarkMover(m);
				for (std::uint32_t root = 0; root < keptRoots.size(); ++root)
					MarkRoot(root);
				for (auto& [slot, written] : writtenSlots)
					if (!std::exchange(written.due, true))
						dueWritten.push_back(slot);
			});
		// The ticket hides the player's third-person body or shows it again: every row under it changes.
		static const FrameGlobals kNoGlobals;
		const auto& globals = a_job.globals ? *a_job.globals : kNoGlobals;
		const void* hidden = globals.thirdPersonHidden ? globals.thirdPersonRoot : nullptr;
		if (hidden != std::exchange(hiddenRoot, hidden))
			markKey(globals.thirdPersonOwner);
		for (const auto m : newMovers)
			MarkMover(m);
		for (const auto r : newRoots)
			MarkRoot(r);
		newMovers.clear();
		newRoots.clear();
		// RaceMenu may be replacing a skin partition. Items with a watched copy's source stay due until a capture records the copy
		// or the copy is freed, so the palette sample sees the new one.
		if (SkinPartitionWatch::Any()) {
			SkinPartitionWatch::Collect(watchedList);
			watchedPartitions.clear();
			watchedPartitions.insert(watchedList.begin(), watchedList.end());
			const auto watches = [&](const Plan::Item& a_item) { return a_item.skinPartition && watchedPartitions.contains(a_item.skinPartition); };
			for (std::uint32_t m = 0; m < keptMovers.size(); ++m)
				if (keptMovers[m].live && watches(keptMovers[m].item))
					MarkMover(m);
			for (std::uint32_t r = 0; r < keptRoots.size(); ++r)
				if (keptRoots[r].live && std::ranges::any_of(keptRoots[r].dependents, watches))
					MarkRoot(r);
		} else if (!watchedPartitions.empty()) {
			watchedPartitions.clear();
		}
		for (const auto m : everyFrameMovers)
			MarkMover(m);
	}

	void FrameValues::Impl::Sample(const Job& a_job)
	{
		DCLF_ZONE("CS.DCLF.FrameValues.Sample");
		const auto& work = *a_job.plan;
		TracyCZoneN(sBegin, "CS.DCLF.FV.S.BeginBuild", true);
		BeginSampledBuild(rows);
		GrowTo(rows, work.slots);
		Fit(palettes, work.boneCapacity);
		Fit(blockOwners, work.boneCapacity);
		auto& out = rows.Mutable();
		Grow(slotSamples, out.size());
		TracyCZoneEnd(sBegin);
		MarkDue(a_job);
		HandKeptSet();
		TracyCZoneN(sList, "CS.DCLF.FV.S.ListItems", true);
		auto& items = sampleItems;
		items.clear();
		items.reserve(dueMovers.size() + (a_job.written.empty() ? 0 : a_job.written.back()->written.size()));
		const std::size_t blocks = palettes.size();
		Grow(listed, out.size());
		Fit(blockListed, blocks);
		const std::size_t slots = out.size();
		for (const auto m : dueMovers)
			ListItem(keptMovers[m].item, true, slots, blocks, items);
		for (auto it = a_job.written.rbegin(); it != a_job.written.rend(); ++it)
			for (const auto& item : (*it)->written)
				ListItem(item, false, slots, blocks, items);
		// Oldest first, so a slot holds its newest item.
		for (const auto* writtenPlan : a_job.written)
			for (const auto& item : writtenPlan->written)
				IndexWritten(item);
		// Written items a move key named. A geometry that became a mover is sampled as one.
		for (const auto slot : dueWritten)
			if (const auto it = writtenSlots.find(slot); it != writtenSlots.end()) {
				it->second.due = false;
				if (!moverAt.contains(it->second.item.geometry.get()))
					ListItem(it->second.item, false, slots, blocks, items);
			}
		dueWritten.clear();
		KeyWrittenItems(items);
		TracyCZoneValue(sList, items.size());
		TracyCZoneEnd(sList);
		TracyCZoneN(sRoots0, "CS.DCLF.FV.S.MarkRootsAndRootView", true);
		MarkSampledRoots();
		const auto* simStep = a_job.sim.get();
		const SampleOut sampleOut{ out, palettes, slotSamples, hiddenRoot, WriterPublish::ReadActors(simStep),
			WriterPublish::ReadObjects(simStep), *a_job.scene, &watchedPartitions };
		ApplyRootViewSamples(a_job, sampleOut);
		auto& changed = sampleChanged;
		for (auto& chunk : changed)
			chunk.Clear();
		SampleBounds(items, sampleBounds);
		changed.resize(sampleBounds.size() - 1);
		TracyCZoneEnd(sRoots0);
		TracyCZoneN(sItems, "CS.DCLF.FV.S.SampleItems", true);
		SampleItems(a_job, items, sampleOut, changed);
		TracyCZoneEnd(sItems);
		TracyCZoneN(sRoots, "CS.DCLF.FV.S.SampleRoots", true);
		TracyCZoneValue(sRoots, dueRoots.size());
		// After the items: roots write their dependents' sun entries and fade nodes.
		std::vector<std::vector<std::uint32_t>> rootChanged(dueRoots.size());
		SampleRoots(sampleOut, rootChanged);
		TracyCZoneEnd(sRoots);
		TracyCZoneN(sMarked, "CS.DCLF.FV.S.MarkSampled", true);
		MarkSampled(changed, rootChanged);
		// The chunks' scratch must not keep the held copies until the next job.
		for (auto& chunk : changed)
			chunk.held.clear();
		for (const auto slot : listedSlots)
			listed[slot] = 0;
		for (const auto block : listedBlocks)
			blockListed[block] = 0;
		listedSlots.clear();
		listedBlocks.clear();
		TracyCZoneEnd(sMarked);
		SampleShadingRows(a_job, a_job.shadingSlots);
		DCLF_ZONE_NAMED(sRegistered, "CS.DCLF.FV.S.Registered", true);
		ForEachRegistered(a_job, Pools::GameSide, [](const Api::FrameRowSet& a_entry, Api::FrameRowSetProducer& a_producer) {
			a_entry.sample(a_producer);
		});
	}

	void FrameValues::Impl::TrackSphere(std::uint64_t a_seq, std::uint32_t a_slot, const BindlessPlacement& a_row)
	{
		// Only slots a ticket wrote can have moved their bound.
		if (lastSphere.size() <= a_slot) {
			lastSphere.resize(std::size_t(a_slot) + 1, std::array<float, 4>{});
			sphereSeq.resize(std::size_t(a_slot) + 1, 0);
		}
		auto& last = lastSphere[a_slot];
		if (std::memcmp(last.data(), a_row.bound, sizeof(a_row.bound)) != 0) {
			std::memcpy(last.data(), a_row.bound, sizeof(a_row.bound));
			sphereSeq[a_slot] = a_seq;
		}
	}

	void FrameValues::Impl::PostSnapshotSpheres(const Job& a_job, const std::vector<BindlessPlacement>& a_out)
	{
		// rowOwners is of the newest sample. A slot a ticket still waits to write may name its next object beside the last one's bound.
		const auto forStaged = [&](auto&& a_visit) {
			for (const auto* ticket : staged)
				for (const auto& [first, count] : ticket->rowRuns)
					for (std::uint32_t slot = first; slot < first + count; ++slot)
						a_visit(slot);
		};
		const std::size_t slots = a_out.size();
		const auto make = [&] {
			auto table = std::make_unique<Direct::SnapshotSpheres>();
			table->seq = a_job.seq;
			table->sphere.resize(slots);
			for (std::size_t i = 0; i < slots; ++i)
				std::memcpy(table->sphere[i].data(), a_out[i].bound, sizeof(a_out[i].bound));
			table->owner.resize(slots, nullptr);
			for (std::size_t i = 0; i < std::min(rowOwners.size(), slots); ++i)
				table->owner[i] = rowOwners[i].geometry;
			return table;
		};
		const auto asked = [&](SphereReader a_reader) { return sphereRequests[static_cast<std::size_t>(a_reader)].wanted.exchange(false, std::memory_order_acq_rel); };
		const auto post = [&](SphereReader a_reader, auto a_table) {
			auto& request = sphereRequests[static_cast<std::size_t>(a_reader)];
			request.slot.Post(std::move(a_table));
			if (const auto answered = request.answered.load(std::memory_order_relaxed))
				answered();
		};
		if (asked(SphereReader::Streaming)) {
			DCLF_ZONE("CS.DCLF.FrameValues.StreamingSpheres");
			auto table = make();
			table->camera = a_job.sphereCamera;
			forStaged([&](std::uint32_t a_slot) {
				if (a_slot < slots)
					table->owner[a_slot] = nullptr;
			});
			post(SphereReader::Streaming, std::move(table));
		}
		if (!asked(SphereReader::ViewLists))
			return;
		DCLF_ZONE("CS.DCLF.FrameValues.SnapshotSpheres");
		auto table = make();
		// Moving slots take the live column every frame.
		table->moving.assign(slots, 0);
		for (std::size_t i = 0; i < std::min(slots, sphereSeq.size()); ++i)
			table->moving[i] = sphereSeq[i] && sphereSeq[i] + 2 > a_job.seq ? 1 : 0;
		const auto mark = [&](std::uint32_t a_slot) {
			if (a_slot < slots)
				table->moving[a_slot] = 1;
		};
		for (const auto& mover : keptMovers)
			if (mover.live) {
				mark(mover.item.slot);
				mark(mover.item.layerSlot);
			}
		// The blend may still draw these between two samples.
		for (const auto& track : rowBlends.All())
			mark(track.first);
		for (const auto& [slot, entry] : turnedRows)
			mark(slot);
		forStaged(mark);
		post(SphereReader::ViewLists, std::move(table));
	}

	void FrameValues::Impl::StoreForwardRows(Job& a_job, const std::vector<BindlessPlacement>& a_out)
	{
		const auto* set = a_job.viewBatches.get();
		// Not kept past this, so the slot can fill the same rows again in its next frame.
		const auto target = std::exchange(a_job.forwardRows, nullptr);
		if (!set || !target)
			return;
		DCLF_ZONE("CS.DCLF.FrameValues.ForwardRows");
		if (target->rows.size() < a_out.size())
			target->rows.resize(a_out.size());
		const auto store = [&](Direct::ViewType a_type, bool a_forwardLanes) {
			for (const auto& batch : set->List(a_type))
				for (std::uint32_t lane = 0; lane < batch.count; ++lane)
					if (const std::uint32_t object = batch.object[lane];
						object < a_out.size() && (!a_forwardLanes || (batch.flags[lane] & Direct::kLaneForward)))
						target->rows[object] = Direct::ForwardSortRowOf(a_out[object]);
		};
		store(Direct::ViewType::Forward, false);
		store(Direct::ViewType::Refraction, false);
		// First person lists its forward part among its other lanes.
		for (std::uint32_t v = 0; v < Extensions::ViewSetCount(); ++v) {
			const auto view = Api::ViewSetAt(v);
			if (Extensions::ViewEntryOf(view).shape.OverMainView())
				store(Direct::ViewTypeOfSet(view), true);
		}
		target->filled.store(true, std::memory_order_release);
	}

	void FrameValues::Impl::StoreLiveSpheres(const Job& a_job, const std::vector<BindlessPlacement>& a_out)
	{
		const auto* set = a_job.viewBatches.get();
		if (!set)
			return;
		DCLF_ZONE("CS.DCLF.FrameValues.LiveSpheres");
		const std::size_t parity = Direct::LiveParity(a_job.seq);
		// A mover's sphere is unknown in the snapshot, so both columns are written every frame.
		for (const auto& ref : set->moverLanes) {
			const auto& batch = set->lists[ref.view][ref.batch];
			const std::uint32_t object = batch.object[ref.lane];
			if (object >= a_out.size())
				continue;
			const auto& bound = a_out[object].bound;
			const auto& live = batch.liveSpheres[parity];
			live.cx[ref.lane] = bound[0];
			live.cy[ref.lane] = bound[1];
			live.cz[ref.lane] = bound[2];
			live.r[ref.lane] = bound[3];
		}
		Direct::NoteLiveSpheres(*set, a_job.seq);
	}

	void FrameValues::RequestSpheres(SphereReader a_reader, void (*a_answered)())
	{
		auto& request = impl->sphereRequests[static_cast<std::size_t>(a_reader)];
		request.answered.store(a_answered, std::memory_order_relaxed);
		request.wanted.store(true, std::memory_order_release);
	}

	std::unique_ptr<Direct::SnapshotSpheres> FrameValues::TakeSpheres(SphereReader a_reader)
	{
		return impl->sphereRequests[static_cast<std::size_t>(a_reader)].slot.Take();
	}

	// The game half samples first-person items, except palette rows class items.
	void FrameValues::Impl::ListItem(const Plan::Item& a_item, bool a_mover, std::size_t a_rows, std::size_t a_blocks, std::vector<Listed>& a_items)
	{
		if ((a_item.firstPerson && a_item.itemClass == Api::FrameValueItemClass::None) || a_item.slot >= a_rows || !a_item.geometry || listed[a_item.slot])
			return;
		// An older plan's item, or a written one that is due again, may name a slot or block a later plan released, whose rows may be another object's now: a
		// recycled block can start anywhere inside the old one.
		const bool layer = a_item.layerSlot != kNoObjectSlot && a_item.layerSlot < a_rows;
		if (Stale(rowOwners, a_item.slot, a_item.slotGeneration) || (layer && Stale(rowOwners, a_item.layerSlot, a_item.layerGeneration)) ||
			(a_item.boneRows && Stale(blockOwners, a_item.boneOffset, a_item.blockGeneration)))
			return;
		// The newest plan's key counts: a written item of a kept mover with another key is older.
		if (!a_mover && a_item.boneRows && a_item.itemClass == Api::FrameValueItemClass::None)
			if (const auto owner = moverAt.find(a_item.geometry.get()); owner != moverAt.end() && keptMovers[owner->second].item.AsKey() != a_item.AsKey())
				return;
		listed[a_item.slot] = 1;
		listedSlots.push_back(a_item.slot);
		auto row = ClaimOwner(rowOwners, a_item.slot, a_item.geometry.get(), a_item.slotGeneration);
		if (layer) {
			const auto layerRow = ClaimOwner(rowOwners, a_item.layerSlot, a_item.geometry.get(), a_item.layerGeneration);
			row.own = row.own && layerRow.own;
			row.continued = row.continued && layerRow.continued;
		}
		const bool palette = a_item.boneRows && std::size_t(a_item.boneOffset) + a_item.boneRows <= a_blocks && !blockListed[a_item.boneOffset];
		Claim block;
		if (palette) {
			blockListed[a_item.boneOffset] = 1;
			listedBlocks.push_back(a_item.boneOffset);
			block = ClaimOwner(blockOwners, a_item.boneOffset, a_item.geometry.get(), a_item.blockGeneration);
		}
		a_items.push_back({ &a_item, palette, a_mover, row.continued, block.continued, row.own, block.own });
	}

	// A root writes its dependents' sun entry and fade node after their rows.
	void FrameValues::Impl::MarkSampledRoots()
	{
		for (const auto slot : listedSlots)
			if (const auto it = slotRoots.find(slot); it != slotRoots.end())
				for (const auto r : it->second)
					MarkRoot(r);
	}

	void FrameValues::Impl::ApplyRootViewSamples(const Job& a_job, const SampleOut& a_out)
	{
		auto& out = a_out.out;
		Changed unsampledChange;
		// A member's place is taken relative to its sample's anchor, so all are staged when that moved, whatever their own values did.
		const bool anchorMoved = std::memcmp(&sampledAnchor, &a_job.times.camera, sizeof(sampledAnchor)) != 0;
		sampledAnchor = a_job.times.camera;
		for (const auto& sample : a_job.rootViewSamples) {
			if (sample.slot >= out.size())
				continue;
			// As in ListItem.
			const bool hasLayer = sample.layerSlot != kNoObjectSlot && sample.layerSlot < out.size();
			if (Stale(rowOwners, sample.slot, sample.slotGeneration) || (hasLayer && Stale(rowOwners, sample.layerSlot, sample.layerGeneration)) ||
				(sample.boneRows && Stale(blockOwners, sample.boneOffset, sample.blockGeneration)))
				continue;
			auto claim = ClaimOwner(rowOwners, sample.slot, sample.geometry, sample.slotGeneration);
			if (hasLayer) {
				const auto layerClaim = ClaimOwner(rowOwners, sample.layerSlot, sample.geometry, sample.layerGeneration);
				claim.own = claim.own && layerClaim.own;
				claim.continued = claim.continued && layerClaim.continued;
			}
			// As SampleListed.
			const auto mode = claim.continued ? kDrawnPrevious : kSampledPrevious;
			// The first-person skeleton steps with the main passes and blends in the first-person camera's space.
			constexpr std::uint8_t clock = kMainClock | kFirstPersonRow;
			const auto write = [&](std::uint32_t a_slot, const BindlessPlacement& a_row, RowTurn a_turn) {
				if (WriteRow(a_out, a_slot, a_row, claim.own && !anchorMoved, { mode, clock, std::move(a_turn) }))
					rows.Mark(a_slot);
			};
			write(sample.slot, sample.row, RowTurn(sample.turn, sample.boneOffset, sample.boneRows));
			if (hasLayer)
				write(sample.layerSlot, sample.layer, RowTurn(sample.turn, 0, 0));
			if (!sample.boneRows)
				continue;
			if (std::size_t(sample.boneOffset) + sample.boneRows > a_out.paletteOut.size())
				continue;
			const auto block = ClaimOwner(blockOwners, sample.boneOffset, sample.geometry, sample.blockGeneration);
			if (sample.palette.size() != sample.boneRows) {
				// The live sample failed: as SamplePalette's.
				Plan::Item item;
				item.boneOffset = sample.boneOffset;
				item.boneRows = sample.boneRows;
				unsampledChange.Clear();
				UnsampledPalette(item, block.own, a_out, unsampledChange);
				blockOwners[sample.boneOffset].continues = false;
				sampledBlocks.insert(sampledBlocks.end(), unsampledChange.blocks.begin(), unsampledChange.blocks.end());
			} else
				WritePalette(a_out, sample.boneOffset, sample.boneRows, block.own && !anchorMoved, block.continued, clock, sample.palette.data(), sampledBlocks, sample.pivots);
		}
	}

	void FrameValues::Impl::WritePalette(const SampleOut& a_out, std::uint32_t a_offset, std::uint32_t a_rows, bool a_own, bool a_continued, std::uint8_t a_clock,
		const void* a_palette, std::vector<StagedBlock>& a_blocks, const std::shared_ptr<const WriterPublish::BonePivots>& a_pivots)
	{
		auto* rows = &a_out.paletteOut[a_offset];
		const std::size_t bytes = std::size_t(a_rows) * sizeof(PaletteRow);
		const bool changes = std::memcmp(rows, a_palette, bytes) != 0;
		if (a_own && !changes)
			return;
		if (changes)
			std::memcpy(rows, a_palette, bytes);
		// Pivots that don't give a bone each stay out: the blend then turns the block about the skin's origin.
		const bool pivots = a_pivots && a_pivots->size() * 3 == a_rows;
		a_blocks.push_back({ .offset = a_offset, .rows = a_rows, .kind = a_continued ? kContinuedBlock : kNewBlock, .clock = a_clock, .pivots = pivots ? a_pivots : nullptr });
	}

	void FrameValues::Impl::SampleItems(const Job& a_job, const std::vector<Listed>& a_items, const SampleOut& a_out, std::vector<Changed>& a_changed)
	{
		auto& executor = ::RenderGraph::Frame::SharedExecutor();
		// A class's beginRun belongs to the producer alone.
		PaletteRuns paletteRuns;
		BeginPaletteRuns(a_job, a_items, paletteRuns);
		executor.ParallelFor("CS.DCLF.FrameValues.Items", a_changed.size(), 1, [&](std::size_t a_begin, std::size_t a_end) {
			for (std::size_t c = a_begin; c < a_end; ++c) {
				DCLF_ZONE("CS.DCLF.FrameValues.Items");
				SampleChunk(a_job, a_items, paletteRuns, sampleBounds[c], sampleBounds[c + 1], a_out, a_changed[c]);
			}
		});
		for (std::size_t c = 0; c < paletteRuns.size(); ++c)
			if (paletteRuns[c].entry)
				paletteRuns[c].entry->endRun({ a_job.paletteInputs[c], paletteRuns[c].items });
	}

	// Split by cost, so the frame's particle systems spread over the pool instead of filling one or two chunks.
	void FrameValues::Impl::SampleBounds(const std::vector<Listed>& a_items, std::vector<std::size_t>& a_bounds)
	{
		a_bounds.clear();
		a_bounds.push_back(0);
		std::size_t cost = 0;
		for (std::size_t i = 0; i < a_items.size(); ++i) {
			const auto& listed = a_items[i];
			const bool classRows = listed.palette && listed.item->itemClass != Api::FrameValueItemClass::None;
			cost += 1 + (classRows ? listed.item->boneRows / kSampleRowsPerUnit : 0);
			if (cost >= kSampleChunkCost || i + 1 - a_bounds.back() == kSampleGrain) {
				a_bounds.push_back(i + 1);
				cost = 0;
			}
		}
		if (a_bounds.back() != a_items.size())
			a_bounds.push_back(a_items.size());
	}

	void FrameValues::Impl::BeginPaletteRuns(const Job& a_job, const std::vector<Listed>& a_items, PaletteRuns& a_runs)
	{
		std::array<std::size_t, Api::kPaletteRowsClasses> counts{};
		for (std::size_t c = 0; c < a_runs.size(); ++c)
			a_runs[c].entry = Extensions::PaletteRows(static_cast<Api::FrameValueItemClass>(c + 1));
		const auto classOf = [&](const Listed& a_listed) -> std::size_t {
			const auto c = static_cast<std::size_t>(a_listed.item->itemClass);
			return a_listed.palette && c != 0 && c <= a_runs.size() && a_runs[c - 1].entry ? c : 0;
		};
		for (const auto& listed : a_items)
			if (const auto c = classOf(listed))
				++counts[c - 1];
		for (std::size_t c = 0; c < a_runs.size(); ++c)
			a_runs[c].items.reserve(counts[c]);
		for (std::uint32_t i = 0; i < a_items.size(); ++i)
			if (const auto c = classOf(a_items[i]))
				a_runs[c - 1].items.push_back({ a_items[i].item->geometry.get(), nullptr, i });
		for (std::size_t c = 0; c < a_runs.size(); ++c)
			if (a_runs[c].entry)
				a_runs[c].entry->beginRun({ a_job.paletteInputs[c], a_runs[c].items });
	}

	// Class items are written per class at once, then finished in place so the chunk's lists keep the run's order.
	void FrameValues::Impl::SampleChunk(const Job& a_job, const std::vector<Listed>& a_items, const PaletteRuns& a_runs, std::size_t a_begin, std::size_t a_end,
		const SampleOut& a_out, Changed& a_mine)
	{
		ItemScratch scratch;
		for (std::size_t c = 0; c < a_runs.size(); ++c) {
			const auto& items = a_runs[c].items;
			const auto first = std::lower_bound(items.begin(), items.end(), a_begin,
				[](const Api::PaletteRowsItem& a_item, std::size_t a_listed) { return a_item.listed < a_listed; });
			scratch.cursors[c] = static_cast<std::size_t>(first - items.begin());
		}
		for (std::size_t i = a_begin; i < a_end; ++i)
			SampleListed(a_items[i], a_runs, a_out, a_mine, scratch);
		if (!scratch.deferred)
			return;
		WriteDeferred(a_job, a_runs, *scratch.deferred);
		FinishDeferred(a_out, a_mine, *scratch.deferred);
	}

	FrameValues::Impl::RowSource FrameValues::Impl::SourceOf(const Listed& a_listed, const SampleOut& a_out, Changed& a_mine)
	{
		const auto& item = *a_listed.item;
		RowSource source;
		if (item.itemClass == Api::FrameValueItemClass::None) {
			// A skin slot keyed before FrameValues listed it has no row in the record yet.
			if (const auto* actor = a_out.actors ? a_out.actors->Find(item.geometry.get(), &source.record) : nullptr; actor && actor->rows) {
				source.actor = actor;
				source.transform = &actor->transform;
				source.turn = actor->turn;
				source.clock = source.record ? ActorClockOf(*source.record) : kNoClock;
				source.drawnIsWorld = actor->drawnIsWorld;
				return source;
			}
			if (const auto* object = a_out.objects ? a_out.objects->Find(item.geometry.get()) : nullptr) {
				source.transform = &object->transform;
				source.turn = object->turn;
				source.clock = RowClockOf(object->clock);
				source.drawnIsWorld = object->drawnIsWorld;
				return source;
			}
		}
		const ScenePublish::Placement* placement = nullptr;
		const auto state = a_out.scene.PlacementOf(item.geometry.get(), placement);
		if (placement) {
			source.transform = &placement->transform;
			source.turn = placement->turn;
			source.drawnIsWorld = placement->drawnIsWorld;
			return source;
		}
		// With no placement from the write hooks, the row keeps its owner's last transform (a new owner's draws nothing) and its next good sample
		// starts anew. One the world update has not written yet (Pending) is not counted as a miss.
		if (a_listed.own)
			source.turn = a_out.samples[item.slot].turn.turn;
		a_mine.unsampledSlots.push_back(item.slot);
		if (state == ScenePublish::ChainState::Unknown)
			Engine::LiveReads::NoteMiss(Engine::LiveReads::Miss::Placement, item.geometry.get(),
				[&] { return Engine::LiveReads::Describe(item.geometry.get(), a_listed.mover ? "mover's placement" : "written item's placement"); });
		return source;
	}

	void FrameValues::Impl::SampleListed(const Listed& a_listed, const PaletteRuns& a_runs, const SampleOut& a_out, Changed& a_mine, ItemScratch& a_scratch)
	{
		auto& out = a_out.out;
		auto& row = a_scratch.row;
		auto& layer = a_scratch.layer;
		const auto& item = *a_listed.item;
		const bool own = a_listed.own;
		const auto paletteClass = static_cast<std::uint32_t>(item.itemClass);
		const bool deferred = a_listed.palette && paletteClass != 0 && paletteClass <= a_runs.size() && a_runs[paletteClass - 1].entry;
		const Api::PaletteRowsItem* classItem = deferred ? &a_runs[paletteClass - 1].items[a_scratch.cursors[paletteClass - 1]++] : nullptr;
		// Reads no engine memory.
		const bool firstPerson = item.firstPerson;
		const bool hasLayer = !firstPerson && item.layerSlot != kNoObjectSlot && item.layerSlot < out.size();
		bool hidden = false;  // under the ticket's hidden root
		RowSource source;
		if (firstPerson) {
			// Its class writes only the transform half, and the scene has no other half for it.
			if (own)
				row = out[item.slot];
			else {
				ScenePublish::OtherHalf none;
				KeptOtherHalf(nullptr, nullptr, none);
				ItemFromLast(item, nullptr, none, row, layer);
			}
		} else {
			ScenePublish::OtherHalf scene;
			if (!ComposeRow(a_out.scene, item, item.listedRoot.get(), a_listed.mover ? ScenePublish::ReadKind::Mover : ScenePublish::ReadKind::Written,
					a_listed.mover ? "mover's other half" : "written item's other half", scene))
				KeptOtherHalf(own ? &out[item.slot] : nullptr, own && hasLayer ? &out[item.layerSlot] : nullptr, scene);
			if (!classItem)
				source = SourceOf(a_listed, a_out, a_mine);
			if (source.transform)
				ItemFromRecords(item, *source.transform, scene, row, layer);
			else
				ItemFromLast(item, own ? &out[item.slot] : nullptr, scene, row, layer);
			hidden = a_out.hiddenRoot && Under(*item.geometry, a_out.hiddenRoot);
			if (hidden) {
				HideRow(row);
				HideRow(layer);
			}
		}
		// The drawn rows take the previous transform the last render drew, so a repeated snapshot draws without motion and a render after skipped
		// updates moves from what was really drawn. That goes for a row that keeps its last sample too. LOD keeps its current transform.
		const bool drawnPrevious = source.transform ? a_listed.continued && !source.drawnIsWorld : own && !firstPerson && !classItem;
		const auto mode = drawnPrevious ? kDrawnPrevious : kSampledPrevious;
		const auto write = [&](std::uint32_t a_slot, const BindlessPlacement& a_row, RowTurn a_turn) {
			if (WriteRow(a_out, a_slot, a_row, own, { mode, source.clock, std::move(a_turn) }))
				a_mine.slots.push_back(a_slot);
		};
		// Its row waits for its class's write.
		Deferred* waiting = classItem ? &Defer(a_listed, paletteClass - 1, *classItem, a_scratch) : nullptr;
		if (waiting) {
			waiting->row = row;
			waiting->hidden = hidden;
			waiting->slotsAt = a_mine.slots.size();
		} else
			write(item.slot, row, RowTurn(source.turn, item.boneOffset, item.boneRows));
		if (hasLayer)
			write(item.layerSlot, layer, RowTurn(source.turn, 0, 0));
		if (!waiting && a_listed.palette)
			SamplePalette(item, a_listed.paletteContinued, a_listed.paletteOwn, a_out, a_mine, source.actor, source.record);
	}

	FrameValues::Impl::Deferred& FrameValues::Impl::Defer(const Listed& a_listed, std::uint32_t a_class, const Api::PaletteRowsItem& a_classItem, ItemScratch& a_scratch)
	{
		if (!a_scratch.deferred) {
			// About 20 KB, reused per thread. Every field is written before it is read.
			static thread_local std::unique_ptr<DeferredChunk> threadChunk;
			if (!threadChunk)
				threadChunk = std::make_unique<DeferredChunk>();
			threadChunk->count = threadChunk->rowCount = 0;
			a_scratch.deferred = threadChunk.get();
		}
		auto& chunk = *a_scratch.deferred;
		auto& deferred = chunk.items[chunk.count++];
		deferred.listed = &a_listed;
		deferred.paletteClass = a_class;
		deferred.state = a_classItem.state;
		deferred.paletteAt = chunk.rowCount;
		chunk.rowCount += a_listed.item->boneRows;
		return deferred;
	}

	void FrameValues::Impl::WriteDeferred(const Job& a_job, const PaletteRuns& a_runs, DeferredChunk& a_deferred)
	{
		auto& chunk = a_deferred;
		chunk.rows.assign(chunk.rowCount, PaletteRow{});
		// A class that expands per render does it in the render half, with the drawn camera.
		std::uint32_t next = 0;
		for (std::uint32_t c = 0; c < a_runs.size(); ++c) {
			const std::uint32_t first = next;
			const bool renderExpands = a_runs[c].entry && a_runs[c].entry->expand;
			for (std::uint32_t k = 0; k < chunk.count; ++k) {
				auto& deferred = chunk.items[k];
				if (deferred.paletteClass != c)
					continue;
				const auto& item = *deferred.listed->item;
				deferred.write = next;
				deferred.renderExpands = renderExpands;
				chunk.writes[next++] = { deferred.state, item.firstPerson, item.boneRows, chunk.rows[deferred.paletteAt].v };
			}
			if (next != first)
				a_runs[c].entry->sampleChunk(
					{ a_job.paletteInputs[c], std::span(chunk.writes).subspan(first, next - first) });
		}
	}

	// In reverse, so inserting at a later place leaves earlier ones unchanged.
	void FrameValues::Impl::FinishDeferred(const SampleOut& a_out, Changed& a_mine, DeferredChunk& a_deferred)
	{
		for (std::uint32_t k = a_deferred.count; k-- > 0;) {
			auto& deferred = a_deferred.items[k];
			auto& write = a_deferred.writes[deferred.write];
			const auto& item = *deferred.listed->item;
			auto& row = deferred.row;
			if (write.placed) {
				std::memcpy(row.world, write.world, sizeof(row.world));
				std::memcpy(row.previousWorld, write.world, sizeof(row.previousWorld));
				std::memcpy(row.bound, write.bound, sizeof(row.bound));
				// The class's bound came with its write, over the hidden one.
				if (deferred.hidden)
					HideRow(row);
			}
			// Relative to its sample's eye, so it is staged with every sample: the eye moves while the row stays.
			const bool anchored = item.firstPerson && write.placed;
			const std::uint8_t clock = anchored ? kMainClock | kFirstPersonRow | (write.blends ? 0 : kNewestOnly) : kNoClock;
			if (WriteRow(a_out, item.slot, row, deferred.listed->own && !anchored, { kSampledPrevious, clock, {} }))
				a_mine.slots.insert(a_mine.slots.begin() + static_cast<std::ptrdiff_t>(deferred.slotsAt), item.slot);
			// A block whose write handed a copy is expanded by every render's upload. A write that could have and did not drops the block's earlier
			// copy, and its rows are staged even when equal: the drawn rows hold the last expansion.
			const bool held = deferred.renderExpands && write.held;
			if (deferred.renderExpands)
				a_mine.held.push_back({ item.boneOffset, item.boneRows, static_cast<std::uint8_t>(deferred.paletteClass), item.firstPerson, std::move(write.held) });
			// A new owner's block is staged even when equal, as above.
			auto* rows = &a_out.paletteOut[item.boneOffset];
			const std::size_t bytes = std::size_t(item.boneRows) * sizeof(PaletteRow);
			if (!held && (deferred.renderExpands || !deferred.listed->paletteOwn || std::memcmp(rows, write.palette, bytes) != 0)) {
				std::memcpy(rows, write.palette, bytes);
				a_mine.blocks.push_back({ .offset = item.boneOffset, .rows = item.boneRows, .kind = kClassBlock });
			}
		}
	}

	void FrameValues::Impl::UnsampledPalette(const Plan::Item& a_item, bool a_own, const SampleOut& a_out, Changed& a_mine)
	{
		a_mine.unsampledBlocks.push_back(a_item.boneOffset);
		if (a_own)
			return;
		thread_local std::vector<PaletteRow> t_zeros;
		if (t_zeros.size() < a_item.boneRows)
			t_zeros.resize(a_item.boneRows, PaletteRow{});
		WritePalette(a_out, a_item.boneOffset, a_item.boneRows, a_own, false, kNoClock, t_zeros.data(), a_mine.blocks);
	}

	void FrameValues::Impl::SamplePalette(const Plan::Item& a_item, bool a_continued, bool a_own, const SampleOut& a_out, Changed& a_mine,
		const WriterPublish::ActorGeometry* a_published, const WriterPublish::ActorRecord* a_record)
	{
		const auto& item = a_item;
		// RaceMenu may have stored a new partition. The main thread reads the skin (MeshReleaseWatch::CheckHolders).
		if (item.skinPartition && a_out.watched && a_out.watched->contains(item.skinPartition))
			MeshReleaseWatch::NoteHolder(item.geometry, nullptr, item.skinPartition);
		auto& geometry = *item.geometry;
		const float* current = nullptr;
		// An actor's palette steps on its record's clock; a placement's has none.
		std::uint8_t clock = kNoClock;
		const std::shared_ptr<const WriterPublish::BonePivots>* pivots = nullptr;
		const ScenePublish::Placement* placement = nullptr;
		// The actor's record publishes no palette for a skin whose bones it could not read (one from an earlier 3D, or one with an unbound bone). The
		// block then keeps its owner's last rows, or a new owner's draws nothing.
		if (a_published && a_published->bonesStale)
			return UnsampledPalette(item, a_own, a_out, a_mine);
		if (a_published && a_record && a_published->paletteRows == item.boneRows) {
			// A skin its publish saw replaced outside the engine's writers (its capture is asked for) still takes the record's palette. Holding the last
			// rows would freeze the skin in place while the body moves.
			clock = ActorClockOf(*a_record);
			current = a_record->palette[a_published->paletteAt].data();
			pivots = &a_published->pivots;
		} else if (const auto placedState = a_out.scene.PlacementOf(&geometry, placement);
			placement && placement->palette && placement->palette->size() == item.boneRows) {
			// A skin no actor record carries: its palette from the placement its writers took.
			current = placement->palette->front().data();
		} else {
			// The skin was replaced by one with another bone count, and the plan still draws the old one, whose bones may be freed: the block
			// waits for the new skin's plan as a stale one does. A plan that doesn't follow the capture its publish asked for is a miss.
			constexpr std::uint32_t kSkinPlanPublishes = 64;
			if (a_published && a_published->skinUnplanned && a_published->skinUnplanned <= kSkinPlanPublishes)
				return UnsampledPalette(item, a_own, a_out, a_mine);
			// Out of the world (it draws nothing), or placed before the world update wrote its bones: no palette yet.
			if (placedState == ScenePublish::ChainState::OutOfWorld || placedState == ScenePublish::ChainState::Pending)
				return UnsampledPalette(item, a_own, a_out, a_mine);
			// No record: the miss is counted.
			Engine::LiveReads::NoteMiss(Engine::LiveReads::Miss::Palette, &geometry, [&] {
				return fmt::format("{} rows, actor record {} ({} rows), placement {}: {}", item.boneRows, a_record != nullptr, a_published ? a_published->paletteRows : 0u,
					placement && placement->palette ? placement->palette->size() : 0u, Engine::LiveReads::Describe(&geometry, "skin"));
			});
			return UnsampledPalette(item, a_own, a_out, a_mine);
		}
		::DCLF::Diagnostics::Notify(::DCLF::Diagnostics::PaletteBlockSampled{ clock != kNoClock && a_record ? a_record->actor : nullptr, &geometry,
			a_published ? a_published->skinPartition : item.skinPartition, item.boneOffset, item.boneRows });
		WritePalette(a_out, item.boneOffset, item.boneRows, a_own, a_continued, clock, current, a_mine.blocks,
			pivots ? *pivots : std::shared_ptr<const WriterPublish::BonePivots>{});
	}

	void FrameValues::Impl::SampleRoots(const SampleOut& a_out, std::vector<std::vector<std::uint32_t>>& a_rootChanged)
	{
		auto& out = a_out.out;
		::RenderGraph::Frame::SharedExecutor().ParallelFor("CS.DCLF.FrameValues.Roots", dueRoots.size(), 16, [&](std::size_t a_begin, std::size_t a_end) {
			DCLF_ZONE("CS.DCLF.FrameValues.Roots");
			for (std::size_t r = a_begin; r < a_end; ++r) {
				const auto& root = keptRoots[dueRoots[r]];
				for (const auto& dependent : root.dependents) {
					// A dependent whose slot a plan released is stale: the slot may be another object's now.
					if (dependent.firstPerson || dependent.slot >= out.size() || !dependent.geometry || Stale(rowOwners, dependent.slot, dependent.slotGeneration) ||
						(dependent.layerSlot != kNoObjectSlot && Stale(rowOwners, dependent.layerSlot, dependent.layerGeneration)))
						continue;
					// The other half comes from the table. Without it the dependent's rows keep their values.
					ScenePublish::OtherHalf scene;
					if (!ComposeRow(a_out.scene, dependent, root.root.get(), ScenePublish::ReadKind::Root, "root dependent's other half", scene))
						continue;
					const auto write = [&](std::uint32_t a_slot, const float* a_fade) {
						auto half = std::to_array(scene.half);
						std::memcpy(half.data() + 4, a_fade, sizeof(BindlessPlacement::lodFadeNode));
						auto* row = reinterpret_cast<float*>(&out[a_slot]) + offsetof(BindlessPlacement, sunEntry) / sizeof(float);
						if (std::memcmp(row, half.data(), sizeof(half)) == 0)
							return;
						std::memcpy(row, half.data(), sizeof(half));
						a_rootChanged[r].push_back(a_slot);
					};
					write(dependent.slot, scene.half + 4);
					if (dependent.layerSlot != kNoObjectSlot && dependent.layerSlot < out.size())
						write(dependent.layerSlot, scene.layerFade);
				}
			}
		});
	}

	void FrameValues::Impl::MarkSampled(const std::vector<Changed>& a_changed, const std::vector<std::vector<std::uint32_t>>& a_rootChanged)
	{
		for (const auto& chunk : a_changed) {
			for (const auto slot : chunk.slots)
				rows.Mark(slot);
			sampledBlocks.insert(sampledBlocks.end(), chunk.blocks.begin(), chunk.blocks.end());
			sampledHeld.insert(sampledHeld.end(), chunk.held.begin(), chunk.held.end());
			for (const auto slot : chunk.unsampledSlots)
				if (slot < rowOwners.size())
					rowOwners[slot].continues = false;
			for (const auto offset : chunk.unsampledBlocks)
				if (offset < blockOwners.size())
					blockOwners[offset].continues = false;
		}
		for (const auto& slots : a_rootChanged)
			for (const auto slot : slots)
				rows.Mark(slot);
	}

	void FrameValues::Impl::SampleShadingRows(const Job& a_job, std::size_t a_slots)
	{
		DCLF_ZONE("CS.DCLF.FrameValues.Shading");
		BeginSampledBuild(shading);
		GrowTo(shading, a_slots);
		auto& out = shading.Mutable();
		// Each slot once, by its newest item, since the slot may have been reused.
		auto& items = shadingItemsScratch;
		items.clear();
		items.reserve(a_job.shadingItems.size());
		Grow(shadingListed, out.size());
		for (auto it = a_job.shadingItems.rbegin(); it != a_job.shadingItems.rend(); ++it)
			if (it->slot < out.size() && it->property && !std::exchange(shadingListed[it->slot], 1))
				items.push_back(&*it);
		for (const auto* item : items)
			shadingListed[item->slot] = 0;
		constexpr std::size_t kGrain = 128;
		std::vector<std::vector<std::uint32_t>> changed((items.size() + kGrain - 1) / kGrain);
		const auto& scene = *a_job.scene;
		::RenderGraph::Frame::SharedExecutor().ParallelFor("CS.DCLF.FrameValues.Shading", items.size(), kGrain, [&](std::size_t a_begin, std::size_t a_end) {
			DCLF_ZONE("CS.DCLF.FrameValues.Shading");
			FrameGlobals::Scope scope(a_job.globals);
			auto& mine = changed[a_begin / kGrain];
			for (std::size_t i = a_begin; i < a_end; ++i) {
				const auto& item = *items[i];
				BindlessShading row = out[item.slot];
				const auto& property = *item.property.get();
				// The row from the inputs the property's write hooks recorded. With none, the row keeps its last values and the
				// miss is counted.
				LightingShadingInputs inputs;
				const auto state = scene.ShadingOf(&property, item.geometry.get(), inputs);
				// Out of the world it draws nothing: the row keeps its values.
				if (state == ScenePublish::ChainState::OutOfWorld)
					continue;
				if (state != ScenePublish::ChainState::Known) {
					Engine::LiveReads::NoteMiss(Engine::LiveReads::Miss::Shading, &property,
						[&] { return Engine::LiveReads::Describe(item.geometry.get(), "shading item's geometry"); });
					continue;
				}
				if (const std::uint8_t port = Extensions::PortOfRtti(property.GetRTTI()))
					Extensions::SamplePortShading(port, property, item.pass, item.member, row, item.emissive, &inputs);
				else {
					// The derive reads the copy of the fade node the main thread took (CaptureDeriveNodes).
					const auto* fadeNode = item.fadeNodeCopy ? reinterpret_cast<const RE::BSFadeNode*>(item.fadeNodeCopy->data()) : nullptr;  // lifetime-ok: a CS-owned copy
					SampleShadingFrom(inputs, fadeNode, item.pass, item.member, row, item.emissive);
				}
				// The shading fields come only from the captures below, not from SampleShading.
				if (std::memcmp(&row, &out[item.slot], sizeof(row)) != 0) {
					out[item.slot] = row;
					mine.push_back(item.slot);
				}
			}
		});
		for (const auto& slots : changed)
			for (const auto slot : slots)
				shading.Mark(slot);
		for (const auto& [slot, field, value, resources] : pendingFieldValues) {
			if (slot >= out.size())
				continue;
			// The owners follow the drawn rows: they apply with the ticket's staged rows.
			sampledFieldOwners.emplace_back(std::uint64_t(slot) * Extensions::kShadingRowFields + static_cast<std::size_t>(field), resources);
			const auto& range = kShadingFieldRanges[static_cast<std::size_t>(field)];
			auto* fieldBytes = reinterpret_cast<std::byte*>(&out[slot]) + range.offset;
			if (std::memcmp(fieldBytes, value.data(), range.bytes) == 0)
				continue;
			std::memcpy(fieldBytes, value.data(), range.bytes);
			shading.Mark(slot);
		}
		pendingFieldValues.clear();
	}

	void FrameValues::Impl::RunPendingSample(PendingSample& a_pending)
	{
		auto& job = a_pending.job;
		RunSample(job);
		// Never dropped on a worker: once the world is gone, these can be the last references, which run the engine's destructors.
		for (auto& item : job.shadingItems) {
			Snapshot::Retire::Release(RE::NiPointer<RE::NiRefObject>(std::move(item.property)));
			Snapshot::Retire::Release(RE::NiPointer<RE::NiRefObject>(std::move(item.geometry)));
		}
	}
}
