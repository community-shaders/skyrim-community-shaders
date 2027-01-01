// The coordinator's placement work on the scene lane: move events into move keys, the placement set,
// and the plan published when that set changes.

#include "Internal.h"
#include "SceneRenderer/Extensions/ObjectContributors.h"

namespace SceneRenderer::Scene
{
	void Coordinator::DrainMoveEvents()
	{
		// A reference's animation pushes several in a row.
		const void* last = nullptr;
		moveEvents.Drain([&](const void* a_key) {
			if (a_key != std::exchange(last, a_key))
				movedKeys.push_back(a_key);
		});
		for (const auto& node : nodeChanged)
			// The mirror's chain, since the scene work reads no engine memory.
			for (const void* at = node.get(); at; at = mirror.Parent(at))
				if (const auto* record = mirror.Node(at); record && record->userData) {
					movedKeys.push_back(record->userData);
					break;
				}
	}

	const void* Coordinator::MoveKeyOf(const RE::BSGeometry& a_geometry, const RE::NiNode* a_categoryNode) const
	{
		for (const void* object = &a_geometry; object && object != a_categoryNode; object = mirror.Parent(object))
			if (const auto* record = mirror.Node(object); record && record->userData)
				return record->userData;
		return a_categoryNode;
	}

	Coordinator::PlacementPlan& Coordinator::WalkPlan()
	{
		if (!placementPlan) {
			placementPlan = std::make_shared<PlacementPlan>();
			placementPlan->walk = walkSerial;
		}
		return *placementPlan;
	}

	Coordinator::PlannedKey Coordinator::PlacedKeyOf(RE::BSGeometry* a_geometry, Tracked& a_tracked)
	{
		const std::uint32_t slot = a_tracked.slot;
		PlannedKey key{ a_geometry, slot, slot < tables.layerOf.size() ? tables.layerOf[slot] : kNoObjectSlot, 0, 0, a_tracked.entryRoot,
			ViewRoot(a_tracked.categoryNode), Api::FrameValueItemClass::None };
		key.slotGeneration = tables.SlotGeneration(slot);
		key.layerGeneration = key.layerSlot != kNoObjectSlot ? tables.SlotGeneration(key.layerSlot) : 0;
		if (slot < tables.boneRows.size() && (tables.objects[slot].flags & kObjectPaletteBlock) && tables.boneRows[slot]) {
			key.boneOffset = tables.boneOffset[slot];
			key.boneRows = tables.boneRows[slot];
			key.blockGeneration = tables.BoneGeneration(slot);
			// A palette rows member's block holds its class's rows, such as a particle system's quads, not a skin's palette.
			if (const auto* record = mirror.Geometry(a_geometry)) {
				key.itemClass = Extensions::PlannedItemClass(true, record->type, record->skin != nullptr);
				if (key.itemClass == Api::FrameValueItemClass::None)
					key.skinPartition = record->skinPartition;
			}
		}
		return key;
	}

	Coordinator::PlacementPlan::Item Coordinator::PlanItemOf(RE::BSGeometry* a_geometry, Tracked& a_tracked)
	{
		PlacementPlan::Item item;
		static_cast<PlannedKey&>(item) = PlacedKeyOf(a_geometry, a_tracked);
		item.geometry = a_tracked.geometry;
		item.listedRoot = OwnedRoot(a_tracked.entryRoot);
		return item;
	}

	bool Coordinator::IsPlacedMover(const Tracked& a_tracked) const
	{
		// An actor's skeleton moves with no controller or body on its chain, through Havok's behaviour graph.
		return (a_tracked.moverTraits & (kTraitMoves | kTraitRootMoves | kTraitSkin | kTraitActor)) && a_tracked.geometry &&
		       a_tracked.slot < tables.objects.size();
	}

	void Coordinator::NoteMover(RE::BSGeometry* a_geometry, const Tracked& a_tracked)
	{
		const bool placed = IsPlacedMover(a_tracked);
		if (placed ? (moverSet.insert(a_geometry), true) : moverSet.erase(a_geometry) != 0)
			placementMoversTouched.push_back(a_geometry);
	}

	void Coordinator::QueueRoots()
	{
		// Cell update passes recompute a still root's bound once its reference had a move event, as FireSpitCooking drifts by a tenth of
		// a unit with nothing under it moving.
		for (const void* key : movedKeys) {
			const auto it = referenceRoot.find(key);
			if (it == referenceRoot.end() || movingRoots.contains(it->second) || !rootDependents.Find(it->second))
				continue;
			if (stillRoots.insert(it->second).second)
				placementRootsTouched.push_back(it->second);
		}
		movedKeys.clear();
	}

	void Coordinator::TouchPlaced(RE::BSGeometry* a_geometry)
	{
		if (!a_geometry)
			return;
		if (plannedMovers.contains(a_geometry))
			placementMoversTouched.push_back(a_geometry);
		if (const auto it = tracked.find(a_geometry); it != tracked.end())
			TouchPlacedDependent(it->second.listedRoot, a_geometry);
	}

	void Coordinator::SyncPlacementSet()
	{
		// A slot's change may change the key of its planned object. A log this reader cannot continue makes the set anew.
		auto& log = tables.changeLog;
		if (!placementCursor.Continues(log, tablesGeneration)) {
			placementCursor.Restart(tablesGeneration);
			placementDirty = true;
		} else if (!placementDirty) {
			for (const auto& change : placementCursor.Unread(log)) {
				if (change.slot < tables.objectGeometry.size())
					TouchPlaced(tables.objectGeometry[change.slot]);
			}
		}
		placementCursor.Advance(log);
		if (viewRoots != plannedViewRoots)
			placementDirty = true;
	}

	std::optional<Coordinator::PlannedKey> Coordinator::PlannedMoverNow(RE::BSGeometry* a_geometry)
	{
		if (!moverSet.contains(a_geometry))
			return std::nullopt;
		const auto it = tracked.find(a_geometry);
		if (it == tracked.end() || !IsPlacedMover(it->second)) {
			moverSet.erase(a_geometry);
			return std::nullopt;
		}
		return PlacedKeyOf(a_geometry, it->second);
	}

	bool Coordinator::PlannedRootNow(const RE::NiAVObject* a_root)
	{
		if (!movingRoots.contains(a_root) && !stillRoots.contains(a_root))
			return false;
		if (rootDependents.Find(a_root) && rootOwners.contains(a_root))
			return true;
		stillRoots.erase(a_root);
		return false;
	}

	std::optional<Coordinator::PlannedKey> Coordinator::PlannedDependentNow(const RE::NiAVObject* a_root, const void* a_geometry) const
	{
		const auto it = tracked.find(static_cast<RE::BSGeometry*>(const_cast<void*>(a_geometry)));
		if (it == tracked.end() || it->second.listedRoot != a_root || it->second.slot == kNoObjectSlot || it->second.slot >= tables.objects.size())
			return std::nullopt;
		const std::uint32_t layer = it->second.layerSlot != kNoObjectSlot && tables.IsLayer(it->second.layerSlot) ? it->second.layerSlot : kNoObjectSlot;
		PlannedKey key{ a_geometry, it->second.slot, layer };
		key.slotGeneration = tables.SlotGeneration(key.slot);
		key.layerGeneration = layer != kNoObjectSlot ? tables.SlotGeneration(layer) : 0;
		return key;
	}

	void Coordinator::DiffPlacementSet(PlacementPlan& a_plan, bool a_reset)
	{
		if (a_reset) {
			// The consumer clears its kept set.
			a_plan.reset = true;
			plannedMovers.clear();
			plannedRoots.clear();
			placementMoversTouched.assign(moverSet.begin(), moverSet.end());
			placementRootsTouched.clear();
			for (const auto& [root, moving] : movingRoots)
				placementRootsTouched.push_back(root);
			for (const auto* root : stillRoots)
				if (!movingRoots.contains(root))
					placementRootsTouched.push_back(root);
			placementDependentsTouched.clear();
		}
		for (auto* geometry : placementMoversTouched) {
			const auto now = PlannedMoverNow(geometry);
			const auto planned = plannedMovers.find(geometry);
			if (!now) {
				if (planned != plannedMovers.end()) {
					a_plan.moversLeft.push_back(geometry);
					plannedMovers.erase(planned);
				}
				continue;
			}
			if (planned != plannedMovers.end() && planned->second == *now)
				continue;
			a_plan.movers.push_back(PlanItemOf(geometry, tracked.find(geometry)->second));
			plannedMovers.insert_or_assign(geometry, *now);
		}
		ankerl::unordered_dense::map<const RE::NiAVObject*, std::size_t> rootAt;
		auto rootEntry = [&](const RE::NiAVObject* a_root) -> PlacementPlan::Root& {
			const auto [it, inserted] = rootAt.try_emplace(a_root, a_plan.roots.size());
			if (inserted)
				a_plan.roots.emplace_back().root = OwnedRoot(a_root);
			return a_plan.roots[it->second];
		};
		auto dependentItem = [&](const PlannedKey& a_key) {
			PlacementPlan::Item item;
			static_cast<PlannedKey&>(item) = a_key;
			item.geometry = tracked.find(static_cast<RE::BSGeometry*>(const_cast<void*>(a_key.object)))->second.geometry;
			return item;
		};
		for (const auto* root : placementRootsTouched) {
			const bool listed = PlannedRootNow(root);
			const auto planned = plannedRoots.find(root);
			if (!listed) {
				if (planned != plannedRoots.end()) {
					plannedRoots.erase(planned);
					a_plan.rootsLeft.push_back(root);
				}
				continue;
			}
			if (planned != plannedRoots.end())
				continue;
			auto& entry = rootEntry(root);
			auto& dependents = plannedRoots[root];
			for (auto* geometry : *rootDependents.Find(root))
				if (const auto key = PlannedDependentNow(root, geometry)) {
					entry.dependents.push_back(dependentItem(*key));
					dependents.insert_or_assign(geometry, *key);
				}
		}
		for (const auto& [root, geometry] : placementDependentsTouched) {
			const auto planned = plannedRoots.find(root);
			if (planned == plannedRoots.end())
				continue;
			auto& dependents = planned->second;
			const auto now = PlannedDependentNow(root, geometry);
			const auto was = dependents.find(geometry);
			if (!now) {
				if (was != dependents.end()) {
					dependents.erase(was);
					a_plan.dependentsLeft.emplace_back(root, geometry);
				}
				continue;
			}
			if (was != dependents.end() && was->second == *now)
				continue;
			rootEntry(root).dependents.push_back(dependentItem(*now));
			dependents.insert_or_assign(geometry, *now);
		}
		placementMoversTouched.clear();
		placementRootsTouched.clear();
		placementDependentsTouched.clear();
	}

	void Coordinator::PublishPlacementPlan()
	{
		DCLF_ZONE("CS.DCLF.Scene.Placements");
		// Between two worlds no publication takes a plan. One made and dropped by each pass would also come back through the retirement chain,
		// whose return wakes the next pass, without an end. The next world's first plan is a reset, which names every mover and root anew.
		if (!::Snapshot::Holders::Current(passWorld)) {
			placementDirty = true;
			movedKeys.clear();
			placementMoversTouched.clear();
			placementRootsTouched.clear();
			placementDependentsTouched.clear();
			return;
		}
		// A pass that spanned the whole gap between two worlds never came through the return above.
		if (std::exchange(plannedWorld, passWorld) != passWorld)
			placementDirty = true;
		// Only what changed since the last plan is compared, so motion alone needs no plan. The coordinator keeps keys and slots only,
		// and copies references into a plan, so the pump never holds one across passes.
		QueueRoots();
		SyncPlacementSet();
		const bool written = placementPlan && !placementPlan->written.empty();
		const auto objectSlots = static_cast<std::uint32_t>(tables.objects.size());
		const std::uint32_t boneCapacity = tables.BoneCapacity();
		const bool sized = objectSlots != plannedObjectSlots || boneCapacity != plannedBoneCapacity;
		// Owners a release ended go to FrameValues with the next plan, even one that changes nothing else.
		const bool released = !tables.releasedSlots.empty() || !tables.releasedBlocks.empty();
		const bool reset = placementDirty;
		const bool touched = reset || !placementMoversTouched.empty() || !placementRootsTouched.empty() || !placementDependentsTouched.empty();
		if (!written && !sized && !touched && !released) {
			placementPlan.reset();
			return;
		}
		auto& plan = WalkPlan();
		const std::size_t joinedBefore = plan.movers.size() + plan.roots.size();
		if (touched)
			DiffPlacementSet(plan, reset);
		placementDirty = false;
		plannedViewRoots = viewRoots;
		const bool changed = plan.reset || plan.movers.size() + plan.roots.size() != joinedBefore || !plan.moversLeft.empty() || !plan.rootsLeft.empty() ||
		                     !plan.dependentsLeft.empty();
		if (!changed && !written && !sized && !released) {
			placementPlan.reset();
			return;
		}
		plan.slotsReleased.insert(plan.slotsReleased.end(), tables.releasedSlots.begin(), tables.releasedSlots.end());
		plan.blocksReleased.insert(plan.blocksReleased.end(), tables.releasedBlocks.begin(), tables.releasedBlocks.end());
		tables.releasedSlots.clear();
		tables.releasedBlocks.clear();
		plannedObjectSlots = objectSlots;
		plannedBoneCapacity = boneCapacity;
		plan.slots = objectSlots;
		plan.boneCapacity = boneCapacity;
		// A plan no publication took yet is kept for the next one. Each plan is a delta, so none may be replaced.
		placementPlansReady.push_back(std::exchange(placementPlan, nullptr));
	}
}
