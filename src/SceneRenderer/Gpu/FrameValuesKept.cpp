// The items, movers and roots the producer keeps between jobs, and their owners.

#include "SceneRenderer/Gpu/FrameValuesImpl.h"

namespace SceneRenderer
{
	namespace
	{
		/**
		 * @brief The keys an object moves by: itself, every reference on its chain (or every node above it if there is none), and its nearest
		 * ordered node. A superset of the scene pass's keys. A miss in the scene family's facts is counted and keys the object by itself.
		 * Returns the owning actor's form ID, or 0.
		 */
		RE::FormID KeysOf(const RE::NiAVObject& a_object, std::vector<const void*>& a_out)
		{
			ScenePublish::ChainFacts facts;
			if (ScenePublish::ChainFactsOf(&a_object, facts) != ScenePublish::ChainState::Unknown) {
				a_out = std::move(facts.keys);
				return facts.ownerType == RE::FormType::ActorCharacter ? facts.ownerID : 0;
			}
			Engine::LiveReads::NoteMiss(Engine::LiveReads::Miss::ChainFacts, &a_object, [&] { return Engine::LiveReads::Describe(&a_object, "move keys"); });
			a_out.assign(1, &a_object);
			return 0;
		}

		template <class Index>
		void EraseIndex(std::vector<Index>& a_list, Index a_index)
		{
			if (const auto at = std::find(a_list.begin(), a_list.end(), a_index); at != a_list.end()) {
				*at = a_list.back();
				a_list.pop_back();
			}
		}

		/** @brief Takes a_index off a_key's list. An empty list goes. */
		template <class Lists, class Key>
		void Unlist(Lists& a_lists, Key a_key, std::uint32_t a_index)
		{
			if (const auto it = a_lists.find(a_key); it != a_lists.end()) {
				EraseIndex(it->second, a_index);
				if (it->second.empty())
					a_lists.erase(it);
			}
		}

		/** @brief A free entry of a_kept, or a new one. */
		template <class T>
		std::uint32_t TakeEntry(std::vector<T>& a_kept, std::vector<std::uint32_t>& a_free)
		{
			if (a_free.empty()) {
				a_kept.emplace_back();
				return static_cast<std::uint32_t>(a_kept.size() - 1);
			}
			const std::uint32_t entry = a_free.back();
			a_free.pop_back();
			return entry;
		}
	}

	void FrameValues::Impl::ApplyPlans(const Job& a_job)
	{
		DCLF_ZONE("CS.DCLF.FrameValues.ApplyPlans");
		for (const auto* written : a_job.written)
			ApplyPlan(*written);
	}

	void FrameValues::Impl::ApplyPlan(const Plan& a_plan)
	{
		if (a_plan.reset || !a_plan.moversLeft.empty() || !a_plan.rootsLeft.empty() || !a_plan.dependentsLeft.empty() || !a_plan.movers.empty() || !a_plan.roots.empty())
			keptChanged = true;
		if (a_plan.reset)
			ClearKept();
		// First, so an item that names a released owner is stale from here.
		for (const auto& released : a_plan.slotsReleased) {
			ReleaseOwner(rowOwners, released.at, released.generation);
			sampledRetired.push_back({ released.at, 1, false });
			UnindexWritten(released.at, released.generation);
		}
		for (const auto& released : a_plan.blocksReleased) {
			ReleaseOwner(blockOwners, released.at, released.generation);
			sampledRetired.push_back({ released.at, released.rows, true });
		}
		for (const void* geometry : a_plan.moversLeft)
			RemoveMover(geometry);
		for (const void* node : a_plan.rootsLeft)
			RemoveRoot(node);
		for (const auto& [node, geometry] : a_plan.dependentsLeft)
			RemoveDependent(node, geometry);
		for (const auto& item : a_plan.movers)
			UpsertMover(item);
		for (const auto& root : a_plan.roots)
			UpsertRoot(root);
	}

	void FrameValues::Impl::KeyWrittenItems(const std::vector<Listed>& a_items)
	{
		++writtenJobs;
		for (const auto& entry : a_items) {
			const auto& item = *entry.item;
			if (entry.mover || !item.geometry || item.firstPerson || item.itemClass != Api::FrameValueItemClass::None || moverAt.contains(item.geometry.get()))
				continue;
			auto [it, added] = writtenItems.try_emplace(item.geometry.get());
			auto& kept = it->second;
			const bool listedAgain = std::exchange(kept.listedAt, writtenJobs) == writtenJobs;
			// Written again with another slot, layer, root or palette, the entry takes the newest item, which the list holds first.
			if (!added && (listedAgain || kept.item.AsKey() == item.AsKey()))
				continue;
			ReleaseItem(kept.item);
			kept.item = item;
			// Their other half comes from later records too.
			keptChanged = true;
			// The nearest reference above the geometry, as a key.
			const void* const actorBefore = kept.actor;
			ScenePublish::ChainFacts facts;
			if (ScenePublish::ChainFactsOf(item.geometry.get(), facts) != ScenePublish::ChainState::Unknown) {
				const bool actor = facts.ownerType == RE::FormType::ActorCharacter;
				kept.actor = actor ? facts.owner : nullptr;
				kept.actorID = actor ? facts.ownerID : 0;
			} else
				Engine::LiveReads::NoteMiss(Engine::LiveReads::Miss::ChainFacts, item.geometry.get(),
					[&] { return Engine::LiveReads::Describe(item.geometry.get(), "written item's owner"); });
			// The new target first, so a geometry that stays with its actor is never without one.
			if (kept.actor)
				WriterPublish::Index({ &kept.actor, 1 }, { item.geometry.get(), true, kept.actorID, item.skinPartition, item.boneRows });
			if (actorBefore)
				WriterPublish::Unindex({ &actorBefore, 1 }, item.geometry.get());
		}
		if (writtenJobs % 16)
			return;
		for (auto it = writtenItems.begin(); it != writtenItems.end();) {
			auto& kept = it->second;
			if (writtenJobs - kept.listedAt <= kWrittenKeepJobs && !moverAt.contains(it->first)) {
				++it;
				continue;
			}
			// Each source removes its own target: a geometry that became a mover keeps the mover's.
			if (kept.actor)
				WriterPublish::Unindex({ &kept.actor, 1 }, kept.item.geometry.get());
			if (!moverAt.contains(it->first))
				Leave(kept.item);
			ReleaseItem(kept.item);
			it = writtenItems.erase(it);
			keptChanged = true;
		}
	}

	FrameValues::Impl::Claim FrameValues::Impl::ClaimOwner(std::vector<Owner>& a_owners, std::uint32_t a_at, const void* a_geometry, std::uint64_t a_generation)
	{
		if (a_owners.size() <= a_at)
			a_owners.resize(std::size_t(a_at) + 1);
		auto& owner = a_owners[a_at];
		Claim claim;
		claim.own = owner.geometry == a_geometry && owner.generation == a_generation;
		claim.continued = claim.own && owner.continues;
		owner.geometry = a_geometry;
		owner.generation = a_generation;
		// MarkSampled clears it again for an item that could not be sampled.
		owner.continues = true;
		return claim;
	}

	void FrameValues::Impl::ReleaseOwner(std::vector<Owner>& a_owners, std::uint32_t a_at, std::uint64_t a_generation)
	{
		if (a_owners.size() <= a_at)
			a_owners.resize(std::size_t(a_at) + 1);
		auto& owner = a_owners[a_at];
		owner.released = (std::max)(owner.released, a_generation);
		if (owner.generation <= owner.released) {
			owner.geometry = nullptr;
			owner.continues = false;
		}
	}

	void FrameValues::Impl::Leave(const Plan::Item& a_item)
	{
		const void* geometry = a_item.geometry.get();
		const auto end = [&](std::vector<Owner>& a_owners, std::uint32_t a_at, std::uint64_t a_generation) {
			if (a_at < a_owners.size() && a_owners[a_at].geometry == geometry && a_owners[a_at].generation == a_generation)
				a_owners[a_at].continues = false;
		};
		end(rowOwners, a_item.slot, a_item.slotGeneration);
		if (a_item.layerSlot != kNoObjectSlot)
			end(rowOwners, a_item.layerSlot, a_item.layerGeneration);
		if (a_item.boneRows)
			end(blockOwners, a_item.boneOffset, a_item.blockGeneration);
		// Other entries end once drawn still. A first-person member's never do, as the drawn camera places it every render.
		if (!a_item.firstPerson)
			return;
		sampledRetired.push_back({ a_item.slot, 1, false });
		if (a_item.layerSlot != kNoObjectSlot)
			sampledRetired.push_back({ a_item.layerSlot, 1, false });
		if (a_item.boneRows)
			sampledRetired.push_back({ a_item.boneOffset, a_item.boneRows, true });
	}

	void FrameValues::Impl::IndexWritten(const Plan::Item& a_item)
	{
		if (!a_item.geometry || a_item.firstPerson || a_item.itemClass != Api::FrameValueItemClass::None || a_item.slot == kNoObjectSlot ||
			Stale(rowOwners, a_item.slot, a_item.slotGeneration))
			return;
		auto [it, added] = writtenSlots.try_emplace(a_item.slot);
		auto& written = it->second;
		const bool sameOwner = !added && written.item.geometry.get() == a_item.geometry.get() && written.item.slotGeneration == a_item.slotGeneration;
		ReleaseItem(written.item);
		written.item = a_item;
		// A geometry's chain changes only with a new owner.
		if (sameOwner)
			return;
		for (const void* key : written.keys)
			Unlist(writtenKeys, key, a_item.slot);
		(void)KeysOf(*a_item.geometry, written.keys);
		for (const void* key : written.keys)
			writtenKeys[key].push_back(a_item.slot);
	}

	void FrameValues::Impl::UnindexWritten(std::uint32_t a_slot, std::uint64_t a_released)
	{
		const auto it = writtenSlots.find(a_slot);
		if (it == writtenSlots.end() || (it->second.item.slotGeneration && it->second.item.slotGeneration > a_released))
			return;
		for (const void* key : it->second.keys)
			Unlist(writtenKeys, key, a_slot);
		ReleaseItem(it->second.item);
		writtenSlots.erase(it);
	}

	void FrameValues::Impl::ClearWrittenItems()
	{
		for (auto& [geometry, kept] : writtenItems)
			ReleaseItem(kept.item);
		writtenItems.clear();
	}

	void FrameValues::Impl::ClearWrittenSlots()
	{
		for (auto& [slot, written] : writtenSlots)
			ReleaseItem(written.item);
		writtenSlots.clear();
		writtenKeys.clear();
		dueWritten.clear();
	}

	void FrameValues::Impl::ClearKept()
	{
		WriterPublish::Clear();
		ClearWrittenItems();
		for (auto& mover : keptMovers) {
			if (mover.live)
				Leave(mover.item);
			ReleaseItem(mover.item);
		}
		for (auto& root : keptRoots) {
			ReleaseLater(root.root);
			for (auto& dependent : root.dependents)
				ReleaseItem(dependent);
		}
		keptMovers.clear();
		keptRoots.clear();
		freeMovers.clear();
		freeRoots.clear();
		moverAt.clear();
		rootAt.clear();
		liveMovers = liveRoots = 0;
		keyIndex.clear();
		slotRoots.clear();
		everyFrameMovers.clear();
		// The scene publisher's copy names the same geometries and roots.
		keptChanged = true;
		newMovers.clear();
		newRoots.clear();
	}

	void FrameValues::Impl::KeyMover(std::uint32_t a_mover)
	{
		auto& mover = keptMovers[a_mover];
		// Such as camera-facing particles: due every frame, without keys.
		if (mover.item.itemClass != Api::FrameValueItemClass::None) {
			mover.everyFrame = true;
			everyFrameMovers.push_back(a_mover);
			return;
		}
		if (mover.item.firstPerson)
			return;
		const auto actorID = KeysOf(*mover.item.geometry, mover.keys);
		for (const void* key : mover.keys)
			keyIndex[key].movers.push_back(a_mover);
		mover.keyed = true;
		WriterPublish::Index(mover.keys, { mover.item.geometry.get(), true, actorID,
											 mover.item.skinPartition, mover.item.boneRows });
	}

	void FrameValues::Impl::UnkeyMover(std::uint32_t a_mover)
	{
		auto& mover = keptMovers[a_mover];
		if (std::exchange(mover.everyFrame, false))
			EraseIndex(everyFrameMovers, a_mover);
		if (std::exchange(mover.keyed, false)) {
			for (const void* key : mover.keys)
				if (const auto it = keyIndex.find(key); it != keyIndex.end()) {
					EraseIndex(it->second.movers, a_mover);
					if (it->second.movers.empty() && it->second.roots.empty())
						keyIndex.erase(it);
				}
			WriterPublish::Unindex(mover.keys, mover.item.geometry.get());
		}
		mover.keys.clear();
	}

	void FrameValues::Impl::KeyRoot(std::uint32_t a_root)
	{
		auto& root = keptRoots[a_root];
		(void)KeysOf(*root.root, root.keys);
		for (const void* key : root.keys)
			keyIndex[key].roots.push_back(a_root);
		root.keyed = true;
	}

	void FrameValues::Impl::UnkeyRoot(std::uint32_t a_root)
	{
		auto& root = keptRoots[a_root];
		if (std::exchange(root.keyed, false))
			for (const void* key : root.keys)
				if (const auto it = keyIndex.find(key); it != keyIndex.end()) {
					EraseIndex(it->second.roots, a_root);
					if (it->second.movers.empty() && it->second.roots.empty())
						keyIndex.erase(it);
				}
		root.keys.clear();
	}

	void FrameValues::Impl::UpsertMover(const Plan::Item& a_item)
	{
		if (!a_item.geometry)
			return;
		std::uint32_t m;
		if (const auto it = moverAt.find(a_item.geometry.get()); it != moverAt.end()) {
			m = it->second;
			UnkeyMover(m);
			ReleaseItem(keptMovers[m].item);
		} else {
			m = TakeEntry(keptMovers, freeMovers);
			moverAt.emplace(a_item.geometry.get(), m);
			keptMovers[m].live = true;
			++liveMovers;
		}
		keptMovers[m].item = a_item;
		if (moverDue.size() < keptMovers.size())
			moverDue.resize(keptMovers.size(), 0);
		KeyMover(m);
		newMovers.push_back(m);
	}

	void FrameValues::Impl::RemoveMover(const void* a_geometry)
	{
		const auto it = moverAt.find(a_geometry);
		if (it == moverAt.end())
			return;
		const std::uint32_t m = it->second;
		moverAt.erase(it);
		UnkeyMover(m);
		auto& mover = keptMovers[m];
		Leave(mover.item);
		ReleaseItem(mover.item);
		mover.item = {};
		mover.live = false;
		freeMovers.push_back(m);
		--liveMovers;
	}

	void FrameValues::Impl::ListSlotRoot(const Plan::Item& a_item, std::uint32_t a_root)
	{
		for (const std::uint32_t slot : { a_item.slot, a_item.layerSlot })
			if (slot != kNoObjectSlot) {
				auto& rootsOf = slotRoots[slot];
				if (std::find(rootsOf.begin(), rootsOf.end(), a_root) == rootsOf.end())
					rootsOf.push_back(a_root);
			}
	}

	void FrameValues::Impl::UnlistSlotRoot(const Plan::Item& a_item, std::uint32_t a_root)
	{
		for (const std::uint32_t slot : { a_item.slot, a_item.layerSlot })
			if (slot != kNoObjectSlot)
				Unlist(slotRoots, slot, a_root);
	}

	void FrameValues::Impl::UpsertRoot(const Plan::Root& a_root)
	{
		std::uint32_t r;
		if (const auto it = rootAt.find(a_root.root.get()); it != rootAt.end()) {
			r = it->second;
		} else {
			// The coordinator counts this defect.
			if (!a_root.root)
				return;
			r = TakeEntry(keptRoots, freeRoots);
			rootAt.emplace(a_root.root.get(), r);
			auto& root = keptRoots[r];
			root.root = a_root.root;
			root.live = true;
			++liveRoots;
			if (rootDue.size() < keptRoots.size())
				rootDue.resize(keptRoots.size(), 0);
			KeyRoot(r);
		}
		auto& root = keptRoots[r];
		for (const auto& dependent : a_root.dependents) {
			if (!dependent.geometry)
				continue;
			if (const auto at = root.dependentAt.find(dependent.geometry.get()); at != root.dependentAt.end()) {
				auto& kept = root.dependents[at->second];
				UnlistSlotRoot(kept, r);
				ReleaseItem(kept);
				kept = dependent;
			} else {
				root.dependentAt.emplace(dependent.geometry.get(), static_cast<std::uint32_t>(root.dependents.size()));
				root.dependents.push_back(dependent);
			}
			ListSlotRoot(dependent, r);
		}
		newRoots.push_back(r);
	}

	void FrameValues::Impl::RemoveDependent(const void* a_node, const void* a_geometry)
	{
		const auto it = rootAt.find(a_node);
		if (it == rootAt.end())
			return;
		const std::uint32_t r = it->second;
		auto& root = keptRoots[r];
		const auto at = root.dependentAt.find(a_geometry);
		if (at == root.dependentAt.end())
			return;
		const std::uint32_t index = at->second;
		root.dependentAt.erase(at);
		UnlistSlotRoot(root.dependents[index], r);
		ReleaseItem(root.dependents[index]);
		if (index + 1 != root.dependents.size()) {
			root.dependents[index] = std::move(root.dependents.back());
			root.dependentAt.insert_or_assign(root.dependents[index].geometry.get(), index);
		}
		root.dependents.pop_back();
		newRoots.push_back(r);
	}

	void FrameValues::Impl::RemoveRoot(const void* a_node)
	{
		const auto it = rootAt.find(a_node);
		if (it == rootAt.end())
			return;
		const std::uint32_t r = it->second;
		rootAt.erase(it);
		UnkeyRoot(r);
		auto& root = keptRoots[r];
		for (auto& dependent : root.dependents) {
			UnlistSlotRoot(dependent, r);
			ReleaseItem(dependent);
		}
		ReleaseLater(root.root);
		root = {};
		freeRoots.push_back(r);
		--liveRoots;
	}

	void FrameValues::Impl::HandKeptSet()
	{
		chainHeld.store(liveMovers + liveRoots + writtenSlots.size() + writtenItems.size(), std::memory_order_relaxed);
		if (!std::exchange(keptChanged, false))
			return;
		DCLF_ZONE("CS.DCLF.FrameValues.SceneKept");
		auto kept = std::make_shared<ScenePublish::Kept>();
		kept->entries.reserve(liveMovers);
		static std::uint64_t version = 0;
		kept->version = ++version;
		const auto add = [&](const Plan::Item& a_item, const RE::NiPointer<RE::NiAVObject>& a_listedRoot) {
			if (!a_item.geometry || a_item.firstPerson)
				return;
			kept->entries.push_back({ a_item.geometry, a_listedRoot, a_item.layerSlot != kNoObjectSlot });
		};
		for (const auto& mover : keptMovers)
			if (mover.live)
				add(mover.item, mover.item.listedRoot);
		for (const auto& root : keptRoots)
			if (root.live)
				for (const auto& dependent : root.dependents)
					add(dependent, root.root);
		for (const auto& [geometry, written] : writtenItems)
			add(written.item, written.item.listedRoot);
		ScenePublish::Keep(std::move(kept));
	}

	void FrameValues::Impl::MarkMover(std::uint32_t a_mover)
	{
		if (a_mover >= keptMovers.size() || !keptMovers[a_mover].live)
			return;
		if (!std::exchange(moverDue[a_mover], 1))
			dueMovers.push_back(a_mover);
	}

	void FrameValues::Impl::MarkRoot(std::uint32_t a_root)
	{
		if (a_root >= keptRoots.size() || !keptRoots[a_root].live)
			return;
		if (!std::exchange(rootDue[a_root], 1))
			dueRoots.push_back(a_root);
	}
}
