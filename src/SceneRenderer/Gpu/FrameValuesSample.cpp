// The frame values' sampling job: the rows, palettes and shading values it reads from the engine on the preparation pool.

#include "PoseWatch.h"
#include "SceneRenderer/Gpu/FrameValuesImpl.h"
#include "SceneRenderer/Observe/PoseEvents.h"
#include "Utils/Hash.h"

namespace SceneRenderer
{
	namespace
	{
		Api::PaletteRowsFirstPerson firstPersonPalette;

		/**
		 * @brief The other half a row keeps when the scene family has no record of it: its last values (a_last, a_lastLayer), or for a new
		 * row neutral ones: an unbounded sun entry, no fade node and no forward sort.
		 */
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

		/**
		 * @brief A row's other half from the job's table. Without one it is a miss, unless a detach took its geometry or its listed root out of
		 * the world (its plan names them a little longer).
		 */
		bool ComposeRow(const ScenePublish::SceneTable& a_table, const Plan::Item& a_item, const void* a_listedRoot, ScenePublish::ReadKind a_kind, const char* a_where, ScenePublish::OtherHalf& a_out)
		{
			const auto* geometry = a_item.geometry.get();
			const auto state = a_table.Compose(geometry, a_listedRoot, a_item.layerSlot != kNoObjectSlot, a_out);
			const bool composed = state == ScenePublish::ChainState::Known;
			ScenePublish::NoteRead(composed, a_kind);
			if (state == ScenePublish::ChainState::Unknown)
				Engine::LiveReads::NoteMiss(Engine::LiveReads::Miss::OtherHalf, geometry,
					[&] { return Engine::LiveReads::Describe(geometry, a_where) + "; " + a_table.ExplainCompose(geometry, a_listedRoot); });
			return composed;
		}

		/** @brief No view draws the row. Whoever writes a row's bound does this after it. */
		void HideRow(BindlessPlacement& a_row) { a_row.bound[3] = kHiddenBoundRadius; }

		/** @brief The row's other half from the scene family's record, and the layer's row from the row. */
		void ApplyOtherHalf(const ScenePublish::OtherHalf& a_record, bool a_layer, BindlessPlacement& a_row, BindlessPlacement& a_layerRow)
		{
			std::memcpy(a_row.sunEntry, a_record.half, sizeof(a_record.half));
			if (a_layer) {
				a_layerRow = a_row;
				std::memcpy(a_layerRow.lodFadeNode, a_record.layerFade, sizeof(a_record.layerFade));
			}
		}

		/** @brief a_item's row and its layer's: the transform half from a record (an actor's, an object's or a placement) and the other half from a_scene. */
		void ItemFromRecords(const Plan::Item& a_item, const float (&a_transform)[28], const ScenePublish::OtherHalf& a_scene, BindlessPlacement& a_row, BindlessPlacement& a_layer)
		{
			static_assert(sizeof(a_transform) == offsetof(BindlessPlacement, sunEntry));
			std::memcpy(&a_row, a_transform, sizeof(a_transform));
			ApplyOtherHalf(a_scene, a_item.layerSlot != kNoObjectSlot, a_row, a_layer);
		}

		/**
		 * @brief a_item's row and its layer's with the transform half of a_last, the slot's last row, or zeros for a new block: for a class item,
		 * whose class places world, previous world and bound from its own snapshot (FinishDeferred) and whose palette draws nothing until its first
		 * one, and for an item with no placement yet.
		 */
		void ItemFromLast(const Plan::Item& a_item, const BindlessPlacement* a_last, const ScenePublish::OtherHalf& a_scene, BindlessPlacement& a_row, BindlessPlacement& a_layer)
		{
			a_row = a_last ? *a_last : BindlessPlacement{};
			ApplyOtherHalf(a_scene, a_item.layerSlot != kNoObjectSlot, a_row, a_layer);
		}
	}

	FrameValues::FirstPersonPaletteStats FrameValues::TakeFirstPersonPaletteStats()
	{
		FirstPersonPaletteStats out;
		out.writes = firstPersonPalette.writes.exchange(0, std::memory_order_relaxed);
		out.units = firstPersonPalette.units.exchange(0, std::memory_order_relaxed);
		out.farthest = std::bit_cast<float>(firstPersonPalette.farthest.exchange(0, std::memory_order_relaxed));
		return out;
	}

	namespace
	{
		/** @brief Logs a wait of 100 ms or more, at most once a second. The game's animation jobs wait for every sampling job. */
		void NoteLongWait(std::chrono::steady_clock::time_point a_start, const char* a_what, std::uint64_t a_seq)
		{
			const auto now = std::chrono::steady_clock::now();
			const auto ms = std::chrono::duration<double, std::milli>(now - a_start).count();
			if (ms < 100.0)
				return;
			static std::atomic<std::int64_t> last{ 0 };
			const auto tick = std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch()).count();
			if (auto seen = last.load(std::memory_order_relaxed); tick != seen && last.compare_exchange_strong(seen, tick, std::memory_order_relaxed))
				logger::warn("[DCLF] frame values job {}: {} took {:.0f} ms (the sampling jobs behind it, and the engine's animation jobs that wait for them, wait too)",
					a_seq, a_what, ms);
		}
	}

	namespace
	{
		// The stall probe's parts: the snapshot of the sampling job this thread runs, 0 for none.
		thread_local std::uint64_t t_partSnapshot = 0;
		// The items loop's palettes, summed over its chunks while it runs with the parts on: the engine's palette update, then the copy.
		std::atomic<bool> g_paletteParts{ false };
		std::atomic<std::int64_t> g_paletteUpdateNs{ 0 }, g_paletteWriteNs{ 0 }, g_paletteRows{ 0 };
	}

	void FrameValues::Impl::RunSample(Job& a_job, Snapshot::CopyGroup::Member& a_member)
	{
		DCLF_ZONE("CS.DCLF.FrameValues.SampleJob");
		const auto queued = std::chrono::steady_clock::now();
		{
			const StallProbe::GroupPartScope part(StallProbe::GroupPart::SampleTurn, t_partSnapshot);
			WaitTurn(a_job.chain);
		}
		NoteLongWait(queued, "the sampling job's wait for its chain turn", a_job.seq);
		pendingFieldValues.insert(pendingFieldValues.end(), a_job.fieldValues.begin(), a_job.fieldValues.end());
		// Game-side pools' builds open at the floors the last upload opened its builds at.
		for (std::size_t i = 0; i < a_job.registered.size(); ++i)
			a_job.registered[i].oldestContentEpoch = registered[i].sampleFloor;
		const auto start = std::chrono::steady_clock::now();
		{
			const Snapshot::CopyGroup::MemberScope scope;
			try {
				Sample(a_job);
			} catch (const std::exception& e) {
				if (failures++ == 0)
					logger::error("[DCLF] frame values' sampling {} failed: {}; the next upload sends the rows as they are", a_job.seq, e.what());
			}
		}
		// The engine reads are done: the copy group may end and release the engine's later lists. What follows reads only DCLF's rows.
		a_member.Release();
		MarkSampled(a_job.seq);
		// Staged even after a failure: what the job wrote is in the sampled rows, and the next job's build forgets it.
		StageSampled(a_job.seq, a_job.times);
		if (staged.size() > kMaxStaged) {
			OpenDrawnBuilds(drawnFloors);
			ApplyStaged(staged[staged.size() - kMaxStaged - 1]->seq);
			DedupeMoving();
		}
		const auto us = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count());
		sampleUs += us;
		pendingSampleUs += us;
		EndTurn(a_job.chain);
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
			// A written item the key names is sampled again (a non-mover moved in place).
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
		// This frame's keys. For each node Havok wrote, key both the reference above it and the node itself.
		drainedKeys.clear();
		const void* last = nullptr;
		moveKeys += FrameValueMoves::keys.Drain([&](const void* a_key) {
			if (a_key != std::exchange(last, a_key))
				drainedKeys.push_back(a_key);
		});
		// The nodes Havok or a controller wrote pushed themselves and their owner as keys, named in the hook.
		moveNodes += FrameValueMoves::nodePushes.exchange(0, std::memory_order_relaxed);
		for (const void* key : drainedKeys) {
			PoseWatch::OnMoveKey(key, PoseWatch::KeyStep::Drained);
			if (const auto it = keyIndex.find(key); it != keyIndex.end() && !it->second.movers.empty())
				PoseWatch::OnMoveKey(key, PoseWatch::KeyStep::Mapped);
		}
		// The job's records and table say what changed in them (below). The keys name writes that may have come after both: a row sampled
		// for one would take the old value, and nothing would make it due again.
		drainedKeys.clear();
		// The rows follow the records, which a step seals after the writers' keys were drained, so a record the job has not
		// seen makes its actor's movers due (and they settle as keyed movers do).
		if (const auto* actors = WriterPublish::ReadActors(a_job.sim.get()); actors && actors->actors && a_job.sim->version != actorsVersionSeen) {
			actorsVersionSeen = a_job.sim->version;
			if (actorSeqSeen.size() > 4 * actors->actors->size() + 64)
				actorSeqSeen.clear();
			actors->ForEach([&](const void* a_actor, const WriterPublish::ActorRecord& a_record) {
				if (auto& seen = actorSeqSeen[a_actor]; seen != a_record.seq) {
					seen = a_record.seq;
					markKey(a_actor);
					drainedKeys.push_back(a_actor);
				}
			});
		}
		// The same for other movers' records. A table made from the one the producer saw last lists what changed; after a missed
		// table every record's mover comes due once.
		if (const auto* objects = WriterPublish::ReadObjects(a_job.sim.get()); objects && objects->version != objectsVersionSeen) {
			const bool all = objects->after != objectsVersionSeen;
			std::uint64_t marked = 0;
			const auto mark = [&](const RE::BSGeometry* a_geometry) {
				markKey(a_geometry);
				++marked;
			};
			if (all)
				objects->ForEach(mark);
			else
				for (const auto* geometry : *objects->changed)
					mark(geometry);
			objectsVersionSeen = objects->version;
			WriterPublish::NoteObjectMarks(marked, all);
		}
		// The same for what the rows read of the scene. A table lists what changed since the one before it; after a missed one everything
		// comes due once. A geometry with an actor's or object's row is due by its record.
		ScenePublish::SinceSeen(
			a_job.scene->number, sceneSeen, *a_job.scene,
			[&](const ScenePublish::SceneTable& a_table) {
				for (const void* key : *a_table.changed)
					markKey(key);
				const auto* actors = WriterPublish::ReadActors(a_job.sim.get());
				const auto* objects = WriterPublish::ReadObjects(a_job.sim.get());
				for (const void* geometry : *a_table.placed) {
					const auto* published = actors ? actors->Find(static_cast<const RE::BSGeometry*>(geometry)) : nullptr;
					if (!(published && published->rows) && !(objects && objects->Find(static_cast<const RE::BSGeometry*>(geometry))))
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
		// The ticket shows or hides the player's third-person body: every row under it changes, moved or not.
		static const FrameGlobals kNoGlobals;
		const auto& globals = a_job.globals ? *a_job.globals : kNoGlobals;
		const void* hidden = globals.thirdPersonHidden ? globals.thirdPersonRoot : nullptr;
		if (hidden != std::exchange(hiddenRoot, hidden))
			markKey(globals.thirdPersonOwner);
		// The last job's keys and the owed ones come due again so previous transforms and palettes settle. Between two main-only passes
		// of one lane step nothing but the player moved: the NPCs' engine state is what the last job read, so their re-samples would
		// read the same bytes (they were 2 of every 5 jobs' NPC samples in crowd-anim). Only the player's come due then.
		const bool npcsStill = a_job.mainOnly && a_job.npcGeneration == lastMainOnlyGeneration;
		lastMainOnlyGeneration = a_job.mainOnly ? a_job.npcGeneration : Snapshot::LaneStep{};
		const auto markSettling = [&](const void* a_key) {
			if (!npcsStill) {
				markKey(a_key);
				return;
			}
			const auto it = keyIndex.find(a_key);
			if (it == keyIndex.end())
				return;
			for (const auto m : it->second.movers) {
				if (m < keptMovers.size() && keptMovers[m].live && OwnedByPlayer(keptMovers[m].item.geometry.get()))
					MarkMover(m);
				else
					++npcSettlesSkipped;
			}
			for (const auto r : it->second.roots) {
				if (r < keptRoots.size() && keptRoots[r].live && OwnedByPlayer(keptRoots[r].root.get()))
					MarkRoot(r);
				else
					++npcSettlesSkipped;
			}
		};
		for (const void* key : lastKeys)
			markSettling(key);
		for (const void* key : owedKeys)
			markSettling(key);
		owedKeys.clear();
		std::swap(lastKeys, drainedKeys);
		for (const auto m : newMovers)
			MarkMover(m);
		for (const auto r : newRoots)
			MarkRoot(r);
		newMovers.clear();
		newRoots.clear();
		// RaceMenu may be replacing a skin partition. Every item holding a watched copy's source stays due until a capture records the copy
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
		std::optional<StallProbe::GroupPartScope> part(std::in_place, StallProbe::GroupPart::SampleBegin, t_partSnapshot);
		TracyCZoneN(sBegin, "CS.DCLF.FV.S.BeginBuild", true);
		BeginSampledBuild(rows);
		BeginSampledBuild(palettes);
		auto& out = rows.Mutable();
		if (out.size() < work.slots) {
			const std::size_t first = out.size();
			out.resize(work.slots, BindlessPlacement{});
			rows.MarkRange(first, work.slots - first);
		}
		// Two row sets per block, current and previous.
		auto& paletteOut = palettes.Mutable();
		if (const std::size_t paletteRows = 2ull * work.boneCapacity; paletteOut.size() < paletteRows) {
			const std::size_t first = paletteOut.size();
			paletteOut.resize(paletteRows, PaletteRow{});
			palettes.MarkRange(first, paletteRows - first);
		}
		if (rowPrevious.size() < out.size())
			rowPrevious.resize(out.size(), kKeepPrevious);
		if (rowClock.size() < out.size())
			rowClock.resize(out.size(), kNoClock);
		if (rowTurn.size() < out.size())
			rowTurn.resize(out.size());
		if (rowWrite.size() < out.size())
			rowWrite.resize(out.size());
		TracyCZoneEnd(sBegin);
		MarkDue(a_job);
		HandKeptSet();
		part.emplace(StallProbe::GroupPart::SampleList, t_partSnapshot);
		TracyCZoneN(sList, "CS.DCLF.FV.S.ListItems", true);
		auto& items = sampleItems;
		items.clear();
		items.reserve(dueMovers.size() + (a_job.written.empty() ? 0 : a_job.written.back()->written.size()) + settling.size());
		const std::size_t blocks = paletteOut.size() / 2;
		if (listed.size() < out.size())
			listed.resize(out.size(), 0);
		if (blockListed.size() < blocks)
			blockListed.resize(blocks, 0);
		const std::size_t slots = out.size();
		for (const auto m : dueMovers)
			ListItem(keptMovers[m].item, false, true, slots, blocks, items);
		for (auto it = a_job.written.rbegin(); it != a_job.written.rend(); ++it)
			for (const auto& item : (*it)->written)
				ListItem(item, true, false, slots, blocks, items);
		// The plans' written items join the written index, oldest first so a slot holds its newest item.
		for (const auto* writtenPlan : a_job.written)
			for (const auto& item : writtenPlan->written)
				IndexWritten(item);
		// Written items a move key named: sampled again, and settled as written items are. A geometry that became a mover is sampled
		// as one.
		for (const auto slot : dueWritten)
			if (const auto it = writtenSlots.find(slot); it != writtenSlots.end()) {
				it->second.due = false;
				if (!moverAt.contains(it->second.item.geometry.get()))
					ListItem(it->second.item, true, false, slots, blocks, items);
			}
		dueWritten.clear();
		// Carried settling items go last because a slot listed above is newer. They may hold the last engine references.
		auto carried = std::move(settling);
		settling.clear();
		struct HandOver
		{
			std::vector<Plan::Item>& items;
			~HandOver()
			{
				for (auto& item : items) {
					EngineReleases::Push(RE::NiPointer<RE::NiRefObject>(std::move(item.geometry)));
					EngineReleases::Push(RE::NiPointer<RE::NiRefObject>(std::move(item.listedRoot)));
				}
			}
		} handOver{ carried };
		for (const auto& item : carried)
			ListItem(item, true, false, slots, blocks, items);
		KeyWrittenItems(items);
		TracyCZoneValue(sList, items.size());
		TracyCZoneEnd(sList);
		if (t_partSnapshot) {
			const auto palettesListed = std::ranges::count_if(items, [](const Listed& a_listed) { return a_listed.palette; });
			part->Values(static_cast<std::uint32_t>(items.size()), static_cast<std::uint32_t>(palettesListed));
		}
		part.emplace(StallProbe::GroupPart::SampleRootViews, t_partSnapshot);
		TracyCZoneN(sRoots0, "CS.DCLF.FV.S.MarkRootsAndRootView", true);
		MarkSampledRoots();
		const auto* simStep = a_job.sim.get();
		const SampleOut sampleOut{ out, paletteOut, rowPrevious, rowClock, rowTurn, rowWrite, Snapshot::FrameCamera::Owned(), hiddenRoot, WriterPublish::ReadActors(simStep),
			WriterPublish::ReadObjects(simStep), *a_job.scene, &watchedPartitions };
		std::uint64_t rootViewMarked = 0, rootViewPaletteMarked = 0;
		ApplyRootViewSamples(a_job, sampleOut, rootViewMarked, rootViewPaletteMarked);
		auto& changed = sampleChanged;
		for (auto& chunk : changed)
			chunk.Clear();
		SampleBounds(items, sampleBounds);
		changed.resize(sampleBounds.size() - 1);
		TracyCZoneEnd(sRoots0);
		part.reset();
		TracyCZoneN(sItems, "CS.DCLF.FV.S.SampleItems", true);
		SampleItems(a_job, items, sampleOut, changed);
		TracyCZoneEnd(sItems);
		part.emplace(StallProbe::GroupPart::SampleRoots, t_partSnapshot);
		part->Values(static_cast<std::uint32_t>(dueRoots.size()));
		TracyCZoneN(sRoots, "CS.DCLF.FV.S.SampleRoots", true);
		TracyCZoneValue(sRoots, dueRoots.size());
		// Roots write their dependents' sun entries and fade nodes after the items.
		std::vector<std::vector<std::uint32_t>> rootChanged(dueRoots.size());
		SampleRoots(sampleOut, rootChanged);
		TracyCZoneEnd(sRoots);
		part.emplace(StallProbe::GroupPart::SampleMark, t_partSnapshot);
		TracyCZoneN(sMarked, "CS.DCLF.FV.S.MarkSampled", true);
		std::uint64_t marked = 0, paletteMarked = 0;
		MarkSampled(changed, rootChanged, marked, paletteMarked);
		// The held copies went to staging. The chunks' scratch does not keep them alive until the next job.
		for (auto& chunk : changed)
			chunk.held.clear();
		sampled += static_cast<std::uint64_t>(items.size() + a_job.rootViewSamples.size());
		rowsChanged += marked + rootViewMarked;
		paletteRowsChanged += paletteMarked + rootViewPaletteMarked;
		movers += liveMovers;
		moversDue += dueMovers.size();
		roots += liveRoots;
		rootsDue += dueRoots.size();
		for (const auto slot : listedSlots)
			listed[slot] = 0;
		for (const auto block : listedBlocks)
			blockListed[block] = 0;
		listedSlots.clear();
		listedBlocks.clear();
		TracyCZoneEnd(sMarked);
		part.emplace(StallProbe::GroupPart::SampleShading, t_partSnapshot);
		part->Values(static_cast<std::uint32_t>(a_job.shadingItems.size()));
		SampleShadingRows(a_job, a_job.shadingSlots);
		part.emplace(StallProbe::GroupPart::SampleRegistered, t_partSnapshot);
		DCLF_ZONE_NAMED(sRegistered, "CS.DCLF.FV.S.Registered", true);
		ForEachRegistered(a_job, Pools::GameSide, [](const Extensions::FrameRowSetEntry& a_entry, Api::FrameRowSetProducer& a_producer) {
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
		if (streamSpheresWanted.exchange(false, std::memory_order_acq_rel)) {
			DCLF_ZONE("CS.DCLF.FrameValues.StreamingSpheres");
			auto table = std::make_unique<Direct::SnapshotSpheres>();
			table->seq = a_job.seq;
			table->sphere.resize(a_out.size());
			for (std::size_t i = 0; i < a_out.size(); ++i)
				std::memcpy(table->sphere[i].data(), a_out[i].bound, sizeof(a_out[i].bound));
			if (MeshDetail::Enabled()) {
				table->world.resize(a_out.size());
				for (std::size_t i = 0; i < a_out.size(); ++i)
					std::memcpy(table->world[i].data(), a_out[i].world, sizeof(a_out[i].world));
			}
			table->owner.resize(a_out.size(), nullptr);
			for (std::size_t i = 0; i < std::min(rowOwners.size(), a_out.size()); ++i)
				table->owner[i] = rowOwners[i].geometry;
			streamSpheresSlot.Post(std::move(table));
		}
		if (raySpheresWanted.exchange(false, std::memory_order_acq_rel)) {
			DCLF_ZONE("CS.DCLF.FrameValues.RaySceneSpheres");
			auto table = std::make_unique<Direct::SnapshotSpheres>();
			table->seq = a_job.seq;
			table->sphere.resize(a_out.size());
			for (std::size_t i = 0; i < a_out.size(); ++i)
				std::memcpy(table->sphere[i].data(), a_out[i].bound, sizeof(a_out[i].bound));
			raySpheresSlot.Post(std::move(table));
		}
		if (!spheresWanted.exchange(false, std::memory_order_acq_rel))
			return;
		DCLF_ZONE("CS.DCLF.FrameValues.SnapshotSpheres");
		auto table = std::make_unique<Direct::SnapshotSpheres>();
		const std::size_t slots = a_out.size();
		table->seq = a_job.seq;
		table->sphere.resize(slots);
		for (std::size_t i = 0; i < slots; ++i)
			std::memcpy(table->sphere[i].data(), a_out[i].bound, sizeof(a_out[i].bound));
		table->owner.resize(slots, nullptr);
		for (std::size_t i = 0; i < std::min(rowOwners.size(), slots); ++i)
			table->owner[i] = rowOwners[i].geometry;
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
		for (const auto& item : settling)
			mark(item.slot);
		// Under a billboard the bound follows the camera.
		for (const auto& [slot, entry] : turnedRows)
			mark(slot);
		spheresSlot.Post(std::move(table));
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
		const BindlessPlacement* source = a_out.data();
		const std::size_t sourceRows = a_out.size();
		Direct::ForwardSortRow* sortRows = target->rows.data();
		for (const Direct::ViewType type : { Direct::ViewType::Forward, Direct::ViewType::Refraction })
			for (const auto& batch : set->List(type)) {
				const auto* objects = batch.object;
				for (std::uint32_t lane = 0; lane < batch.count; ++lane)
					if (const std::uint32_t object = objects[lane]; object < sourceRows)
						sortRows[object] = Direct::ForwardSortRowOf(source[object]);
			}
		// A view set with a forward part (first person) lists it among its other lanes.
		for (std::uint32_t v = 0; v < Extensions::ViewSetCount(); ++v) {
			const auto view = Api::ViewSetAt(v);
			if (!Extensions::ViewEntryOf(view).shape.forwardPart)
				continue;
			for (const auto& batch : set->List(Direct::ViewTypeOfSet(view)))
				for (std::uint32_t lane = 0; lane < batch.count; ++lane)
					if (const std::uint32_t object = batch.object[lane]; (!batch.flags || (batch.flags[lane] & Direct::kLaneForward)) && object < sourceRows)
						sortRows[object] = Direct::ForwardSortRowOf(source[object]);
		}
		target->filled.store(true, std::memory_order_release);
	}

	void FrameValues::Impl::MeasureDrawnBodies(std::uint64_t a_seq, const std::vector<PaletteRow>& a_palettes) const
	{
		// A skinned geometry's placement row does not follow its actor; its palette does. The body's position is the mean of its bones'
		// skin translations (each bone's three rows hold the translation in w), from the block's current half. Its heading is the yaw
		// of the bones' summed model-forward column (column 1), drawn and in the block's newest blend sample.
		constexpr auto kRows = static_cast<std::size_t>(StallProbe::WatchedRow::kCount);
		std::array<RE::NiPoint3, kRows> at{};
		std::array<float, kRows> heading{}, newestHeading{};
		std::array<bool, kRows> have{};
		const auto headingOf = [](const float* a_rows, std::uint32_t a_count) {
			double x = 0.0, y = 0.0;
			for (std::uint32_t b = 0; b + 3 <= a_count; b += 3) {
				x += a_rows[(b + 0) * 4 + 1];
				y += a_rows[(b + 1) * 4 + 1];
			}
			return static_cast<float>(std::atan2(x, y));
		};
		for (std::size_t k = 0; k < kRows; ++k) {
			const auto [offset, blockRows] = StallProbe::WatchedBlock(static_cast<StallProbe::WatchedRow>(k));
			const auto current = PaletteRowsOf(offset, blockRows).current;
			if (blockRows < 3 || std::size_t(current) + blockRows > a_palettes.size())
				continue;
			double sum[3]{};
			for (std::uint32_t b = 0; b + 3 <= blockRows; b += 3)
				for (std::uint32_t r = 0; r < 3; ++r)
					sum[r] += a_palettes[current + b + r].v[3];
			const double bones = blockRows / 3;
			at[k] = { static_cast<float>(sum[0] / bones), static_cast<float>(sum[1] / bones), static_cast<float>(sum[2] / bones) };
			static_assert(sizeof(PaletteRow) == 4 * sizeof(float));
			heading[k] = headingOf(a_palettes[current].v, blockRows);
			newestHeading[k] = heading[k];
			if (const auto* track = BlockTrackOf(offset, blockRows))
				newestHeading[k] = headingOf(track->Newest().Palette(), blockRows);
			have[k] = true;
		}
		StallProbe::OnDrawnRows(a_seq, at, heading, newestHeading, have);
	}

	void FrameValues::Impl::MeasureSkinSeams(const std::vector<PaletteRow>& a_palettes) const
	{
		// The player's skins share bones (the body's forearms with the hands, for one). A shared bone with the same bind has the same rows
		// in every skin, so its rows match in the newest samples, and the drawn rows must match too unless the skins draw different poses.
		const auto blocks = StallProbe::PlayerBlocks();
		PoseWatch::SkinSeams seams;
		struct Seen
		{
			std::size_t block;
			std::uint32_t bone;
		};
		ankerl::unordered_dense::map<std::uint64_t, Seen> first;
		std::vector<const float*> newest(blocks.size(), nullptr);
		std::vector<bool> blending(blocks.size(), false);
		for (std::size_t k = 0; k < blocks.size(); ++k) {
			const auto [offset, rows] = blocks[k];
			const auto current = PaletteRowsOf(offset, rows).current;
			if (rows < 3 || std::size_t(current) + rows > a_palettes.size())
				continue;
			newest[k] = a_palettes[current].v;
			if (const auto* track = BlockTrackOf(offset, rows)) {
				newest[k] = track->Newest().Palette();
				blending[k] = true;
			}
			++seams.blocks;
			seams.blending += blending[k] ? 1 : 0;
			for (std::uint32_t b = 0; b + 3 <= rows; b += 3) {
				const float* value = newest[k] + std::size_t(b) * 4;
				if (value[0] == 0.0f && value[1] == 0.0f && value[2] == 0.0f)
					continue;
				const auto hash = Util::Fnv1a{}.Bytes(value, 12 * sizeof(float)).Value();
				const auto [it, added] = first.try_emplace(hash, Seen{ k, b });
				if (added || it->second.block == k)
					continue;
				const auto& other = it->second;
				const float* drawnA = a_palettes[PaletteRowsOf(blocks[other.block].first, blocks[other.block].second).current + other.bone].v;
				const float* drawnB = a_palettes[current + b].v;
				float gap = 0.0f;
				for (int r = 0; r < 3; ++r)
					gap = (std::max)(gap, std::abs(drawnA[r * 4 + 3] - drawnB[r * 4 + 3]));
				++seams.shared;
				if (gap > seams.maxGap) {
					seams.maxGap = gap;
					seams.rowsA = blocks[other.block].second;
					seams.rowsB = rows;
					seams.blendingA = blending[other.block];
					seams.blendingB = blending[k];
				}
			}
		}
		PoseWatch::OnSkinSeams(seams);
	}

	void FrameValues::Impl::StoreLiveSpheres(const Job& a_job, const std::vector<BindlessPlacement>& a_out)
	{
		const auto* set = a_job.viewBatches.get();
		if (!set)
			return;
		DCLF_ZONE("CS.DCLF.FrameValues.LiveSpheres");
		const std::size_t parity = Direct::LiveParity(a_job.seq);
		// The set starts both live columns from the snapshot. A mover's sphere is unknown there, so it is written every frame.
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

	void FrameValues::RequestSnapshotSpheres()
	{
		impl->spheresWanted.store(true, std::memory_order_release);
	}

	std::unique_ptr<Direct::SnapshotSpheres> FrameValues::TakeSnapshotSpheres()
	{
		return impl->spheresSlot.Take();
	}

	void FrameValues::RequestStreamingSpheres()
	{
		impl->streamSpheresWanted.store(true, std::memory_order_release);
	}

	std::unique_ptr<Direct::SnapshotSpheres> FrameValues::TakeStreamingSpheres()
	{
		return impl->streamSpheresSlot.Take();
	}

	void FrameValues::RequestRaySceneSpheres()
	{
		impl->raySpheresWanted.store(true, std::memory_order_release);
	}

	std::unique_ptr<Direct::SnapshotSpheres> FrameValues::TakeRaySceneSpheres()
	{
		return impl->raySpheresSlot.Take();
	}

	// First-person items are sampled by the render thread, except palette rows class items.
	void FrameValues::Impl::ListItem(const Plan::Item& a_item, bool a_settles, bool a_mover, std::size_t a_rows, std::size_t a_blocks, std::vector<Listed>& a_items)
	{
		if (a_item.boneRows && a_item.geometry && PoseWatch::On()) {
			PoseWatch::OnItem(a_item.geometry.get(), a_mover ? PoseWatch::ItemStep::DueMover : PoseWatch::ItemStep::Written);
			if (a_item.slot < a_rows && listed[a_item.slot])
				PoseWatch::OnItem(a_item.geometry.get(), PoseWatch::ItemStep::SlotTaken);
		}
		if ((a_item.firstPerson && a_item.itemClass == Api::FrameValueItemClass::None) || a_item.slot >= a_rows || !a_item.geometry || listed[a_item.slot])
			return;
		// An item of an older plan, or a carried settling item, may name a slot or palette block a later plan released. Its owner left,
		// and the rows may be another object's now: a recycled block can start anywhere inside the old one.
		const bool layer = a_item.layerSlot != kNoObjectSlot && a_item.layerSlot < a_rows;
		if (Stale(rowOwners, a_item.slot, a_item.slotGeneration) || (layer && Stale(rowOwners, a_item.layerSlot, a_item.layerGeneration)) ||
			(a_item.boneRows && Stale(blockOwners, a_item.boneOffset, a_item.blockGeneration)))
			return;
		// A kept mover's skin is sampled as the newest plan keys it: a written or settling item of it with another key is older.
		if (a_settles && a_item.boneRows && a_item.itemClass == Api::FrameValueItemClass::None)
			if (const auto owner = moverAt.find(a_item.geometry.get()); owner != moverAt.end() && Plan::Key::Of(keptMovers[owner->second].item) != Plan::Key::Of(a_item))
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
		if (!palette && a_item.boneRows)
			PoseWatch::OnItem(a_item.geometry.get(), PoseWatch::ItemStep::NoPalette);
		a_items.push_back({ &a_item, palette, a_settles, a_mover, row.continued, block.continued, row.own, block.own });
	}

	// A root writes its dependents' sun entry and fade node after their rows, so resample it when any was sampled.
	void FrameValues::Impl::MarkSampledRoots()
	{
		for (const auto slot : listedSlots)
			if (const auto it = slotRoots.find(slot); it != slotRoots.end())
				for (const auto r : it->second)
					MarkRoot(r);
	}

	void FrameValues::Impl::ApplyRootViewSamples(const Job& a_job, const SampleOut& a_out, std::uint64_t& a_marked, std::uint64_t& a_paletteMarked)
	{
		auto& out = a_out.out;
		auto& paletteOut = a_out.paletteOut;
		Changed unsampledChange;
		for (const auto& sample : a_job.rootViewSamples) {
			if (sample.slot >= out.size())
				continue;
			// As ListItem: a sample taken before a plan released its slot or block is stale.
			const bool hasLayer = sample.layerSlot != kNoObjectSlot && sample.layerSlot < out.size();
			if (Stale(rowOwners, sample.slot, sample.slotGeneration) || (hasLayer && Stale(rowOwners, sample.layerSlot, sample.layerGeneration)) ||
				(sample.boneRows && Stale(blockOwners, sample.boneOffset, sample.blockGeneration)))
				continue;
			BindlessPlacement row = sample.row, layer = sample.layer;
			auto claim = ClaimOwner(rowOwners, sample.slot, sample.geometry, sample.slotGeneration);
			if (hasLayer) {
				const auto layerClaim = ClaimOwner(rowOwners, sample.layerSlot, sample.geometry, sample.layerGeneration);
				claim.own = claim.own && layerClaim.own;
				claim.continued = claim.continued && layerClaim.continued;
			}
			// A new owner's first sample has no motion: its previous transform is its current one.
			if (!claim.continued) {
				std::memcpy(row.previousWorld, row.world, sizeof(row.world));
				std::memcpy(layer.previousWorld, layer.world, sizeof(layer.world));
			}
			// As SampleListed: natively the drawn rows take the previous transform from what the last render drew.
			const bool drawnPrevious = a_out.native && claim.continued && !(GeometryPort::kMainPassRenderFlags & 0x10);
			const auto mode = drawnPrevious ? kDrawnPrevious : kSampledPrevious;
			// The first-person skeleton steps with the main passes and blends in the first-person camera's space.
			constexpr std::uint8_t clock = kMainClock | kFirstPersonRow;
			const RowTurn turn(sample.turn, sample.boneOffset, sample.boneRows), layerTurn(sample.turn, 0, 0);
			// A new owner's row is staged even when equal, so the drawn rows start it anew.
			if (!claim.own || std::memcmp(&out[sample.slot], &row, sizeof(row)) != 0 || a_out.rowTurn[sample.slot] != turn) {
				a_out.rowTurn[sample.slot] = turn;
				out[sample.slot] = row;
				a_out.rowPrevious[sample.slot] = mode;
				a_out.rowClock[sample.slot] = clock;
				rows.Mark(sample.slot);
				++a_marked;
			}
			if (hasLayer && (!claim.own || std::memcmp(&out[sample.layerSlot], &layer, sizeof(layer)) != 0 || a_out.rowTurn[sample.layerSlot] != layerTurn)) {
				a_out.rowTurn[sample.layerSlot] = layerTurn;
				out[sample.layerSlot] = layer;
				a_out.rowPrevious[sample.layerSlot] = mode;
				a_out.rowClock[sample.layerSlot] = clock;
				rows.Mark(sample.layerSlot);
				++a_marked;
			}
			if (!sample.boneRows)
				continue;
			const auto at = PaletteRowsOf(sample.boneOffset, sample.boneRows);
			if (std::size_t(at.previous) + sample.boneRows > paletteOut.size() || std::size_t(at.current) + sample.boneRows > paletteOut.size())
				continue;
			const auto block = ClaimOwner(blockOwners, sample.boneOffset, sample.geometry, sample.blockGeneration);
			bool written = false;
			if (sample.current.size() != sample.boneRows || sample.previous.size() != sample.boneRows) {
				// The live sample failed: as SamplePalette's.
				Plan::Item item;
				item.boneOffset = sample.boneOffset;
				item.boneRows = sample.boneRows;
				unsampledChange.Clear();
				written = UnsampledPalette(item, block.own, a_out, unsampledChange);
				blockOwners[sample.boneOffset].continues = false;
				sampledBlocks.insert(sampledBlocks.end(), unsampledChange.blocks.begin(), unsampledChange.blocks.end());
			} else {
				// A new owner's first palette has no motion either.
				const auto* previous = block.continued ? sample.previous.data() : sample.current.data();
				written = WritePalette(a_out, sample.boneOffset, sample.boneRows, block.own, block.continued, clock, sample.current.data(), previous, sampledBlocks, sample.pivots);
			}
			if (written)
				a_paletteMarked += 2 * sample.boneRows;
		}
	}

	bool FrameValues::Impl::WritePalette(const SampleOut& a_out, std::uint32_t a_offset, std::uint32_t a_rows, bool a_own, bool a_continued, std::uint8_t a_clock,
		const void* a_current, const void* a_previous, std::vector<StagedBlock>& a_blocks, const std::shared_ptr<const WriterPublish::BonePivots>& a_pivots)
	{
		auto& paletteOut = a_out.paletteOut;
		const auto at = PaletteRowsOf(a_offset, a_rows);
		const std::size_t bytes = std::size_t(a_rows) * sizeof(PaletteRow);
		const bool previousChanges = std::memcmp(&paletteOut[at.previous], a_previous, bytes) != 0;
		const bool currentChanges = std::memcmp(&paletteOut[at.current], a_current, bytes) != 0;
		if (a_own && !previousChanges && !currentChanges)
			return false;
		// The previous rows first: they may be read from the current ones.
		if (previousChanges)
			std::memcpy(&paletteOut[at.previous], a_previous, bytes);
		if (currentChanges)
			std::memcpy(&paletteOut[at.current], a_current, bytes);
		// Natively the drawn rows take a continued block's previous half from what the last render drew.
		// Pivots that don't give a bone each stay out: the blend then turns the block about the skin's origin.
		const bool pivots = a_pivots && a_pivots->size() * 3 == a_rows;
		// The block is staged as a whole (StageBlocks), so the array's journal does not hold it.
		a_blocks.push_back({ a_offset, a_rows, a_out.native && a_continued, a_clock, pivots ? a_pivots : nullptr });
		return true;
	}

	void FrameValues::Impl::SampleItems(const Job& a_job, const std::vector<Listed>& a_items, const SampleOut& a_out, std::vector<Changed>& a_changed)
	{
		auto& executor = ::RenderGraph::Frame::SharedExecutor();
		// A class's beginRun belongs to the producer alone, so run it before the parallel loop.
		PaletteRuns paletteRuns;
		BeginPaletteRuns(a_job, a_items, paletteRuns);
		// The stall probe's parts: the loop's wall time against its chunks' summed time and CPU.
		const auto partId = t_partSnapshot;
		const auto loopThread = ::GetCurrentThreadId();
		const auto loopBegin = partId ? StallProbe::ClockNs() : 0;
		std::atomic<std::int64_t> chunkNs{ 0 }, chunkCycles{ 0 };
		std::atomic<std::uint32_t> helperChunks{ 0 };
		if (partId) {
			g_paletteUpdateNs.store(0, std::memory_order_relaxed);
			g_paletteWriteNs.store(0, std::memory_order_relaxed);
			g_paletteRows.store(0, std::memory_order_relaxed);
			g_paletteParts.store(true, std::memory_order_relaxed);
		}
		executor.ParallelFor("CS.DCLF.FrameValues.Items", a_changed.size(), 1, [&](std::size_t a_begin, std::size_t a_end) {
			const auto begin = partId ? StallProbe::ClockNs() : 0;
			const auto cycles = partId ? StallProbe::ThreadCycles() : 0;
			for (std::size_t c = a_begin; c < a_end; ++c) {
				DCLF_ZONE("CS.DCLF.FrameValues.Items");
				SampleChunk(a_job, a_items, paletteRuns, sampleBounds[c], sampleBounds[c + 1], a_out, a_changed[c]);
			}
			if (partId) {
				chunkNs.fetch_add(StallProbe::ClockNs() - begin, std::memory_order_relaxed);
				chunkCycles.fetch_add(StallProbe::ThreadCycles() - cycles, std::memory_order_relaxed);
				if (::GetCurrentThreadId() != loopThread)
					helperChunks.fetch_add(1, std::memory_order_relaxed);
			}
		});
		if (partId) {
			const auto chunks = static_cast<std::uint32_t>(a_changed.size());
			StallProbe::OnGroupPart(StallProbe::GroupPart::SampleItems, loopBegin, StallProbe::ClockNs(), partId, chunks, helperChunks.load());
			StallProbe::OnGroupPart(StallProbe::GroupPart::SampleItemsWork, 0, chunkNs.load(), partId, chunks, 0, nullptr, chunkCycles.load());
			g_paletteParts.store(false, std::memory_order_relaxed);
			StallProbe::OnGroupPart(StallProbe::GroupPart::SamplePalettes, g_paletteUpdateNs.load(), g_paletteUpdateNs.load() + g_paletteWriteNs.load(), partId,
				static_cast<std::uint32_t>(g_paletteRows.load()), static_cast<std::uint32_t>(g_paletteWriteNs.load() / 1000));
		}
		for (std::size_t c = 0; c < paletteRuns.size(); ++c)
			if (paletteRuns[c].entry)
				paletteRuns[c].entry->contribution.endRun({ a_job.paletteInputs[c], paletteRuns[c].items });
	}

	// Split by cost, not count, so the frame's particle systems spread over the pool instead of filling one or two chunks.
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
				a_runs[c].entry->contribution.beginRun({ a_job.paletteInputs[c], a_runs[c].items });
	}

	// Class items are deferred and written per class once, then finished in place so the chunk's lists keep the run's order.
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

	void FrameValues::Impl::SampleListed(const Listed& a_listed, const PaletteRuns& a_runs, const SampleOut& a_out, Changed& a_mine, ItemScratch& a_scratch)
	{
		auto& out = a_out.out;
		auto& row = a_scratch.row;
		auto& layer = a_scratch.layer;
		const auto& [itemPointer, palette, settles, mover, continued, paletteContinued, own, paletteOwn] = a_listed;
		const auto& item = *itemPointer;
		const auto paletteClass = static_cast<std::uint32_t>(item.itemClass);
		const bool deferred = palette && paletteClass != 0 && paletteClass <= a_runs.size() && a_runs[paletteClass - 1].entry;
		const Api::PaletteRowsItem* classItem = deferred ? &a_runs[paletteClass - 1].items[a_scratch.cursors[paletteClass - 1]++] : nullptr;
		// A first-person class item reads no engine memory and never settles.
		const bool firstPerson = item.firstPerson;
		bool changes = false;
		// The transform half is a sample's, not the slot's last or a class's.
		bool sampled = false;
		bool hidden = false;  // under the ticket's hidden root
		PlacementRows::Turn turn;
		// An actor's transform half and palette come from the simulation publication's record.
		const WriterPublish::ActorRecord* record = nullptr;
		const WriterPublish::ActorGeometry* published = a_out.actors && !firstPerson && paletteClass == 0 ? a_out.actors->Find(item.geometry.get(), &record) : nullptr;
		// A surface-only geometry (a skin slot keyed before FrameValues listed it) has no row in the record yet.
		if (published && !published->rows)
			published = nullptr;
		// Another mover's transform half comes from its object record.
		const WriterPublish::ObjectRecord* object = !published && a_out.objects && !firstPerson && paletteClass == 0 ? a_out.objects->Find(item.geometry.get()) : nullptr;
		// The transform half of a row no actor or object record carries.
		const ScenePublish::Placement* placement = nullptr;
		bool placementMoving = false;
		// The row's other half. Without one the row keeps its last (a new owner's row takes neutral values).
		ScenePublish::OtherHalf scene;
		if (!firstPerson && !ComposeRow(a_out.scene, item, item.listedRoot.get(), mover ? ScenePublish::ReadKind::Mover : ScenePublish::ReadKind::Written,
								mover ? "mover's other half" : "written item's other half", scene)) {
			const bool lastLayer = own && item.layerSlot != kNoObjectSlot && item.layerSlot < out.size();
			KeptOtherHalf(own ? &out[item.slot] : nullptr, lastLayer ? &out[item.layerSlot] : nullptr, scene);
		}
		if (firstPerson)
			row = out[item.slot];
		else {
			if (published) {
				ItemFromRecords(item, published->transform, scene, row, layer);
				turn = published->turn;
				sampled = true;
				// The presentation measurement's watched bodies: the player's and the watched NPC's palette block.
				if (published->paletteRows && item.boneRows && StallProbe::On())
					StallProbe::OnActorPalette(record->formID, item.geometry.get(), item.boneOffset, item.boneRows);
			} else if (object) {
				ItemFromRecords(item, object->transform, scene, row, layer);
				turn = object->turn;
				sampled = true;
				WriterPublish::NoteObjectRead();
			} else if (classItem)
				ItemFromLast(item, own ? &out[item.slot] : nullptr, scene, row, layer);
			else {
				// The transform half from the table's placement, taken in the write hooks. With none, the row keeps its owner's
				// last transform (a new owner's stays empty and draws nothing) and its next good sample starts anew. A placement the world
				// update has not written yet (Pending) is not a miss; with none at all the miss is counted.
				const auto state = a_out.scene.PlacementOf(item.geometry.get(), placement);
				if (placement) {
					ItemFromRecords(item, placement->transform, scene, row, layer);
					turn = placement->turn;
					sampled = true;
					// The write this row was sampled from last: the engine's next update copied its world to its previous world.
					auto& last = a_out.rowWrite[item.slot];
					if (!own)
						last = {};
					const bool rests = last.Rests(placement->write);
					placementMoving = placement->moving && !rests;
					if (rests) {
						std::memcpy(row.previousWorld, row.world, sizeof(row.world));
						std::memcpy(layer.previousWorld, layer.world, sizeof(layer.world));
					}
				} else {
					ItemFromLast(item, own ? &out[item.slot] : nullptr, scene, row, layer);
					if (own)
						turn = a_out.rowTurn[item.slot].turn;
					a_mine.unsampledSlots.push_back(item.slot);
					if (state == ScenePublish::ChainState::Unknown)
						Engine::LiveReads::NoteMiss(Engine::LiveReads::Miss::Placement, item.geometry.get(),
							[&] { return Engine::LiveReads::Describe(item.geometry.get(), mover ? "mover's placement" : "written item's placement"); });
				}
			}
			hidden = a_out.hiddenRoot && Under(*item.geometry, a_out.hiddenRoot);
			if (hidden) {
				HideRow(row);
				HideRow(layer);
			}
			// A new owner's first sample has no motion: its previous transform is its current one, not the engine's previous (the origin
			// for fresh 3D) nor the slot's last owner's.
			if (!continued && sampled) {
				std::memcpy(row.previousWorld, row.world, sizeof(row.world));
				std::memcpy(layer.previousWorld, layer.world, sizeof(layer.world));
			}
		}
		// Native: the drawn rows take the previous transform the last render drew for the object, not the engine's previous update, so a
		// repeated snapshot draws without motion and a render after skipped updates moves from what was really drawn. LOD keeps its current
		// transform. The sampled row keeps the engine's, so settling works as in guest.
		// A class item's row is placed by its class, with no previous transform, so it has neither flag to read.
		const bool lodPrevious = published ? published->drawnIsWorld :
		                         object    ? object->drawnIsWorld :
		                         placement ? placement->drawnIsWorld :
		                                     false;
		const bool drawnPrevious = sampled && continued && a_out.native && !lodPrevious && !(GeometryPort::kMainPassRenderFlags & 0x10);
		const auto mode = drawnPrevious ? kDrawnPrevious : kSampledPrevious;
		// The record's clock times the row for the presentation blend. A row with no actor or object record has none and draws its newest value.
		const std::uint8_t clock = published && record ? ActorClockOf(*record) : object ? RowClockOf(object->clock) : kNoClock;
		const bool moving = published ? published->moving :
		                    object    ? object->moving :
		                    placement ? placementMoving :
		                                false;
		if (settles && !firstPerson && moving)
			a_mine.settling.push_back(&item);
		const RowTurn slotTurn(turn, item.boneOffset, item.boneRows), layerTurn(turn, 0, 0);
		// A particle snapshot's data is never read here. Its row waits for its class's write.
		Deferred* waiting = classItem ? &Defer(a_listed, paletteClass - 1, *classItem, a_scratch) : nullptr;
		if (waiting) {
			waiting->row = row;
			waiting->hidden = hidden;
			waiting->slotsAt = a_mine.slots.size();
		} else if (!own || std::memcmp(&out[item.slot], &row, sizeof(row)) != 0 || (!firstPerson && a_out.rowTurn[item.slot] != slotTurn)) {
			// A new owner's row is staged even when equal, so the drawn rows start it anew.
			out[item.slot] = row;
			a_out.rowPrevious[item.slot] = mode;
			a_out.rowClock[item.slot] = firstPerson ? kNoClock : clock;
			if (!firstPerson)
				a_out.rowTurn[item.slot] = slotTurn;
			a_mine.slots.push_back(item.slot);
			changes = true;
		}
		if (!firstPerson && item.layerSlot != kNoObjectSlot && item.layerSlot < out.size() && (!own || std::memcmp(&out[item.layerSlot], &layer, sizeof(layer)) != 0 || a_out.rowTurn[item.layerSlot] != layerTurn)) {
			out[item.layerSlot] = layer;
			a_out.rowPrevious[item.layerSlot] = mode;
			a_out.rowClock[item.layerSlot] = clock;
			a_out.rowTurn[item.layerSlot] = layerTurn;
			a_mine.slots.push_back(item.layerSlot);
			changes = true;
		}
		if (waiting) {
			waiting->layerChanged = changes;
			waiting->paletteRunsAt = a_mine.paletteRuns.size();
			waiting->owedAt = a_mine.owed.size();
			return;
		}
		if (published)
			WriterPublish::NoteActorRead(palette, palette && published->paletteRows == item.boneRows);
		if (palette && SamplePalette(item, paletteContinued, paletteOwn, a_out, a_mine, published, record))
			changes = true;
		// Keep sampling a mover until a sample changes nothing, so its previous world and palette settle after motion stops.
		if (mover && changes)
			a_mine.owed.push_back(item.geometry.get());
	}

	FrameValues::Impl::Deferred& FrameValues::Impl::Defer(const Listed& a_listed, std::uint32_t a_class, const Api::PaletteRowsItem& a_classItem, ItemScratch& a_scratch)
	{
		if (!a_scratch.deferred) {
			// About 20 KB, reused per thread since a chunk runs on one thread. Every field is written before it is read.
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
		// Natively the render half owns the camera, so a class that expands per render does it there, with the drawn camera.
		const bool native = Snapshot::FrameCamera::Owned();
		std::uint32_t next = 0;
		for (std::uint32_t c = 0; c < a_runs.size(); ++c) {
			const std::uint32_t first = next;
			const bool renderExpands = native && a_runs[c].entry && a_runs[c].entry->contribution.expand;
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
				a_runs[c].entry->contribution.sampleChunk(
					{ a_job.paletteInputs[c], std::span(chunk.writes).subspan(first, next - first), firstPersonPalette, renderExpands });
		}
	}

	// Reverse order, so inserting at a later place leaves earlier places unchanged.
	void FrameValues::Impl::FinishDeferred(const SampleOut& a_out, Changed& a_mine, DeferredChunk& a_deferred)
	{
		auto& out = a_out.out;
		auto& paletteOut = a_out.paletteOut;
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
			bool changes = deferred.layerChanged;
			if (std::memcmp(&out[item.slot], &row, sizeof(row)) != 0) {
				out[item.slot] = row;
				a_out.rowPrevious[item.slot] = kSampledPrevious;
				a_out.rowClock[item.slot] = kNoClock;
				a_out.rowTurn[item.slot] = {};
				a_mine.slots.insert(a_mine.slots.begin() + static_cast<std::ptrdiff_t>(deferred.slotsAt), item.slot);
				changes = true;
			}
			// A block whose write handed a copy is expanded by every render's upload, and its sampled rows are left as they were. A write
			// that could have and did not drops the block's earlier copy, and its rows are staged even when the sampled ones match them:
			// the drawn rows hold the last expansion, not the sampled rows.
			if (deferred.renderExpands) {
				const bool held = write.held != nullptr;
				a_mine.held.push_back({ item.boneOffset, item.boneRows, static_cast<std::uint8_t>(deferred.paletteClass), item.firstPerson, std::move(write.held) });
				if (held) {
					if (deferred.listed->mover && changes)
						a_mine.owed.insert(a_mine.owed.begin() + static_cast<std::ptrdiff_t>(deferred.owedAt), item.geometry.get());
					continue;
				}
			}
			// A class's block has no previous rows.
			const auto at = PaletteRowsOf(item.boneOffset, item.boneRows);
			const std::size_t bytes = std::size_t(item.boneRows) * sizeof(PaletteRow);
			if (deferred.renderExpands || std::memcmp(&paletteOut[at.current], write.palette, bytes) != 0) {
				std::memcpy(&paletteOut[at.current], write.palette, bytes);
				a_mine.paletteRuns.emplace(a_mine.paletteRuns.begin() + static_cast<std::ptrdiff_t>(deferred.paletteRunsAt), at.current, item.boneRows);
				changes = true;
			}
			if (deferred.listed->mover && changes)
				a_mine.owed.insert(a_mine.owed.begin() + static_cast<std::ptrdiff_t>(deferred.owedAt), item.geometry.get());
		}
	}

	bool FrameValues::Impl::UnsampledPalette(const Plan::Item& a_item, bool a_own, const SampleOut& a_out, Changed& a_mine)
	{
		a_mine.unsampledBlocks.push_back(a_item.boneOffset);
		if (a_own)
			return false;
		thread_local std::vector<PaletteRow> t_zeros;
		if (t_zeros.size() < a_item.boneRows)
			t_zeros.resize(a_item.boneRows, PaletteRow{});
		return WritePalette(a_out, a_item.boneOffset, a_item.boneRows, a_own, false, kNoClock, t_zeros.data(), t_zeros.data(), a_mine.blocks);
	}

	bool FrameValues::Impl::SamplePalette(const Plan::Item& a_item, bool a_continued, bool a_own, const SampleOut& a_out, Changed& a_mine,
		const WriterPublish::ActorGeometry* a_published, const WriterPublish::ActorRecord* a_record)
	{
		const auto& item = a_item;
		// RaceMenu may have stored a new partition. The main thread reads the skin (SkinPartitionWatch::CheckHolders); this job only names it.
		if (item.skinPartition && a_out.watched && a_out.watched->contains(item.skinPartition))
			SkinPartitionWatch::NoteHolder(item.geometry.get(), item.skinPartition);
		// The frame after motion stops, the update copies current to previous. That change keeps the skin due once more so motion vectors settle.
		auto& geometry = *item.geometry;
		const float* current = nullptr;
		const float* previous = nullptr;
		const bool parts = g_paletteParts.load(std::memory_order_relaxed);
		const auto begin = parts ? StallProbe::ClockNs() : 0;
		// The block's last written current, which the engine's update would copy to previous: a continued block's current half.
		const auto at = PaletteRowsOf(item.boneOffset, item.boneRows);
		const bool lastKnown = a_continued && std::size_t(at.current) + item.boneRows <= a_out.paletteOut.size();
		const float* lastCurrent = lastKnown ? a_out.paletteOut[at.current].v : nullptr;
		// An actor's palette steps on its record's clock; a placement's has none.
		std::uint8_t clock = kNoClock;
		const std::shared_ptr<const WriterPublish::BonePivots>* pivots = nullptr;
		const ScenePublish::Placement* placement = nullptr;
		// The actor's record publishes no palette for a skin whose bones it could not read (one from an earlier 3D, or one with an unbound
		// bone). The block then keeps its owner's last rows, or a new owner's draws
		// nothing.
		if (a_published && a_published->bonesStale)
			return UnsampledPalette(item, a_own, a_out, a_mine);
		// A skin its publish saw replaced outside the engine's writers (its capture is asked for) still takes the record's palette when the
		// row count fits the block. Holding the last rows instead froze the skin in place while the body moved, for as long as the plan
		// held the older skin. Counted.
		if (a_published && a_published->skinUnplanned && a_record && a_published->paletteRows == item.boneRows)
			++a_mine.unplannedSkins;
		if (a_published && a_record && a_published->paletteRows == item.boneRows) {
			clock = ActorClockOf(*a_record);
			// The record's palette is current, and previous is what the engine's update would have kept: the block's last
			// current (once a frame, as the sampling job runs once a frame), or the current itself for a new block.
			current = a_record->palette[a_published->paletteAt].data();
			previous = lastCurrent ? lastCurrent : current;
			pivots = &a_published->pivots;
		} else if (const auto placedState = a_out.scene.PlacementOf(&geometry, placement);
			placement && placement->palette && placement->palette->size() == item.boneRows) {
			// A skin no actor record carries: its palette from the placement its writers took, previous as for an actor's.
			current = placement->palette->front().data();
			previous = lastCurrent ? lastCurrent : current;
		} else {
			// The skin was replaced by one with another bone count, and the plan still draws the old one, whose bones may be freed: the block
			// waits for the new skin's plan as a stale one does. A plan that doesn't follow the capture its publish asked for is a miss.
			constexpr std::uint32_t kSkinPlanPublishes = 64;
			if (a_published && a_published->skinUnplanned && a_published->skinUnplanned <= kSkinPlanPublishes) {
				++a_mine.waitingSkins;
				return UnsampledPalette(item, a_own, a_out, a_mine);
			}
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
		// A new owner's first palette has no motion: its previous half is its current one.
		if (!a_continued)
			previous = current;
		const auto updated = parts ? StallProbe::ClockNs() : 0;
		++a_mine.skins;
		::DCLF::Diagnostics::Notify(::DCLF::Diagnostics::PaletteBlockSampled{ clock != kNoClock && a_record ? a_record->actor : nullptr, &geometry,
			a_published ? a_published->skinPartition : item.skinPartition, item.boneOffset, item.boneRows });
		PoseWatch::OnPaletteSampled(geometry, current, item.boneRows);
		PoseWatch::OnItem(&geometry, PoseWatch::ItemStep::Sampled);
		const bool written = WritePalette(a_out, item.boneOffset, item.boneRows, a_own, a_continued, clock, current, previous, a_mine.blocks,
			pivots ? *pivots : std::shared_ptr<const WriterPublish::BonePivots>{});
		if (parts) {
			g_paletteUpdateNs.fetch_add(updated - begin, std::memory_order_relaxed);
			g_paletteWriteNs.fetch_add(StallProbe::ClockNs() - updated, std::memory_order_relaxed);
			g_paletteRows.fetch_add(item.boneRows, std::memory_order_relaxed);
		}
		return written;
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

	void FrameValues::Impl::MarkSampled(const std::vector<Changed>& a_changed, const std::vector<std::vector<std::uint32_t>>& a_rootChanged, std::uint64_t& a_marked,
		std::uint64_t& a_paletteMarked)
	{
		for (const auto& chunk : a_changed) {
			for (const auto* item : chunk.settling)
				settling.push_back(*item);
			owedKeys.insert(owedKeys.end(), chunk.owed.begin(), chunk.owed.end());
		}
		settled += settling.size();
		for (const auto& chunk : a_changed) {
			for (const auto slot : chunk.slots)
				rows.Mark(slot);
			a_marked += chunk.slots.size();
			for (const auto& [first, count] : chunk.paletteRuns) {
				palettes.MarkRange(first, count);
				a_paletteMarked += count;
			}
			for (const auto& block : chunk.blocks)
				a_paletteMarked += 2 * block.rows;
			skins += chunk.skins;
			unplannedSkins += chunk.unplannedSkins;
			waitingSkins += chunk.waitingSkins;
			sampledBlocks.insert(sampledBlocks.end(), chunk.blocks.begin(), chunk.blocks.end());
			sampledHeld.insert(sampledHeld.end(), chunk.held.begin(), chunk.held.end());
			for (const auto slot : chunk.unsampledSlots)
				if (slot < rowOwners.size())
					rowOwners[slot].continues = false;
			for (const auto offset : chunk.unsampledBlocks)
				if (offset < blockOwners.size())
					blockOwners[offset].continues = false;
		}
		for (std::size_t r = 0; r < dueRoots.size(); ++r) {
			for (const auto slot : a_rootChanged[r])
				rows.Mark(slot);
			a_marked += a_rootChanged[r].size();
			if (!a_rootChanged[r].empty())
				owedKeys.push_back(keptRoots[dueRoots[r]].root.get());
		}
	}

	void FrameValues::Impl::SampleShadingRows(const Job& a_job, std::size_t a_slots)
	{
		DCLF_ZONE("CS.DCLF.FrameValues.Shading");
		BeginSampledBuild(shading);
		auto& out = shading.Mutable();
		if (out.size() < a_slots) {
			const std::size_t first = out.size();
			out.resize(a_slots, BindlessShading{});
			shading.MarkRange(first, a_slots - first);
		}
		// Each slot once, by its newest item, since the slot may have been reused.
		auto& items = shadingItemsScratch;
		items.clear();
		items.reserve(a_job.shadingItems.size());
		if (shadingListed.size() < out.size())
			shadingListed.resize(out.size(), 0);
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
					Extensions::SamplePortShading(port, property, item.pass, item.member, row, &inputs);
				else {
					// A shading contribution's derive reads the copy of the fade node the main thread took (CaptureDeriveNodes).
					const auto* fadeNode = item.fadeNodeCopy ? reinterpret_cast<const RE::BSFadeNode*>(item.fadeNodeCopy->data()) : nullptr;  // lifetime-ok: a CS-owned copy
					SampleShadingFrom(inputs, property, fadeNode, item.pass, item.member, row);
					for (float& c : row.shading.emitColor)
						c *= item.emissiveScale;
				}
				// The shading fields come only from the captures below, not from SampleShading.
				if (std::memcmp(&row, &out[item.slot], sizeof(row)) != 0) {
					out[item.slot] = row;
					mine.push_back(item.slot);
				}
			}
		});
		std::uint64_t marked = 0, wetMarked = 0;
		for (const auto& slots : changed) {
			for (const auto slot : slots)
				shading.Mark(slot);
			marked += slots.size();
		}
		for (const auto& [slot, field, value, resources] : pendingFieldValues) {
			if (slot >= out.size())
				continue;
			// The owners follow the drawn rows: they apply with the ticket's staged rows.
			sampledFieldOwners.emplace_back(std::uint64_t(slot) * Extensions::kShadingRowFields + static_cast<std::size_t>(field), resources);
			const auto& range = kShadingFieldRanges[static_cast<std::size_t>(field)];
			auto* fieldBytes = reinterpret_cast<std::byte*>(&out[slot]) + range.offset;
			if (std::memcmp(fieldBytes, value.data(), range.bytes) == 0)
				continue;
			// A value naming a pool row keeps the bytes it replaces until a version holds the row. A newer value keeps the oldest.
			if (const auto* entry = FieldEntryOf(field); entry && entry->contribution.rowsOf) {
				auto [held, made] = heldFields.try_emplace(std::uint64_t(slot) * Extensions::kShadingRowFields + static_cast<std::size_t>(field));
				if (made)
					std::memcpy(held->second.previous.data(), fieldBytes, range.bytes);
				held->second.pool = entry->contribution.rowsOf.index;
				held->second.row = std::bit_cast<std::uint32_t>(value[entry->contribution.rowWord]);
			}
			std::memcpy(fieldBytes, value.data(), range.bytes);
			shading.Mark(slot);
			++wetMarked;
		}
		pendingFieldValues.clear();
		shadingSampled += items.size();
		shadingChanged += marked;
		wetnessChanged += wetMarked;
	}

	void FrameValues::Impl::RunPendingSample(PendingSample& a_pending)
	{
		auto& job = a_pending.job;
		const auto snapshotId = a_pending.snapshotId;
		if (snapshotId)
			StallProbe::OnLookHop(StallProbe::LookHop::SampleIn, 0.0f, 0.0f, snapshotId);
		const auto startNs = snapshotId ? StallProbe::ClockNs() : 0;
		const auto cycles = snapshotId ? StallProbe::ThreadCycles() : 0;
		t_partSnapshot = snapshotId;
		RunSample(job, a_pending.member);
		t_partSnapshot = 0;
		if (snapshotId) {
			StallProbe::OnLookHop(StallProbe::LookHop::SampleOut, 0.0f, 0.0f, snapshotId);
			StallProbe::OnGroupPart(StallProbe::GroupPart::SampleJob, a_pending.dispatchNs, StallProbe::ClockNs(), snapshotId,
				static_cast<std::uint32_t>((startNs - a_pending.dispatchNs) / 1000), 0, nullptr, StallProbe::ThreadCycles() - cycles);
		}
		// Never dropped on a worker: once the world is gone, these can be the last references, which run the engine's destructors.
		for (auto& item : job.shadingItems) {
			EngineReleases::Push(RE::NiPointer<RE::NiRefObject>(std::move(item.property)));
			EngineReleases::Push(RE::NiPointer<RE::NiRefObject>(std::move(item.geometry)));
		}
	}
}
