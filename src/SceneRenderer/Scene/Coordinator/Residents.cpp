// The coordinator's residents on the scene lane: resident slots marked, dropped and kept alive, and fade nodes held for the slots' listings.

#include "Internal.h"
#include "Utils/Zones.h"

#include "SceneRenderer/EngineAccess/EngineAccess.h"

namespace SceneRenderer::Scene
{
	void Coordinator::HoldHiddenPipeline(const RE::BSGeometry* a_geometry, std::uint32_t a_slot)
	{
		if (!IsResidentSlot(a_slot) || a_slot >= tables.objects.size() || tables.IsLayer(a_slot))
			return;
		const std::uint32_t pipeline = tables.objects[a_slot].pipelineIndex;
		if (pipeline >= tables.pipelines.size() || !tables.pipelineSlots.Alive(pipeline))
			return;
		ReleaseHiddenHold(a_geometry);
		auto& hold = hiddenHolds[a_geometry];
		hold.Move(tables.pipelineSlots, SlotReference::To(tables.pipelineSlots, pipeline));
		++GrownTo(hiddenHoldCount, pipeline);
		hiddenHoldTouched.push_back(pipeline);
	}

	void Coordinator::ReleaseHiddenHold(const RE::BSGeometry* a_geometry)
	{
		const auto it = hiddenHolds.find(a_geometry);
		if (it == hiddenHolds.end())
			return;
		const std::uint32_t pipeline = it->second.slot;
		it->second.Drop(tables.pipelineSlots);
		hiddenHolds.erase(it);
		--hiddenHoldCount[pipeline];
		hiddenHoldTouched.push_back(pipeline);
	}

	void Coordinator::MarkResidentSlot(std::uint32_t a_slot, bool a_fading)
	{
		NoteResidentTouched(a_slot);
		// Shown again: its own binding counts from here.
		if (!hiddenHolds.empty() && a_slot < tables.objectGeometry.size())
			ReleaseHiddenHold(tables.objectGeometry[a_slot]);
		if (residentPos.size() <= a_slot)
			residentPos.resize(std::max<std::size_t>(a_slot + 1, tables.objects.size()), kNotResident);
		ComponentsResident(a_slot);
		GrownTo(residentFading, a_slot) = a_fading ? 1 : 0;
		if (residentPos[a_slot] != kNotResident)
			return;
		residentPos[a_slot] = static_cast<std::uint32_t>(residents.size());
		residents.push_back(a_slot);
		if (a_slot < tables.residentSlot.size())
			tables.residentSlot[a_slot] = 1;
	}

	void Coordinator::DropResidentSlot(std::uint32_t a_slot, bool a_restore)
	{
		if (!IsResidentSlot(a_slot))
			return;
		NoteResidentTouched(a_slot);
		const std::uint32_t at = residentPos[a_slot];
		const std::uint32_t last = residents.back();
		residents[at] = last;
		residentPos[last] = at;
		residents.pop_back();
		residentPos[a_slot] = kNotResident;
		UnstageBinding(a_slot);
		ComponentsLeft(a_slot);
		if (a_slot < tables.residentSlot.size()) {
			tables.residentSlot[a_slot] = 0;
			tables.NoteChange(a_slot, kChangeMembership);
		}
		if (a_restore)
			ResetAccumulatedHalf(a_slot);
		// A layer and its base are members together.
		if (const std::uint32_t partner = tables.PartnerOf(a_slot); partner != kNoObjectSlot)
			DropResidentSlot(partner, a_restore);
	}

	void Coordinator::StageBinding(std::uint32_t a_slot, std::uint32_t a_pipeline, std::uint32_t a_material)
	{
		auto [it, fresh] = stagedBindings.try_emplace(a_slot);
		if (!fresh && it->second.pipeline.slot == a_pipeline && it->second.material.slot == a_material)
			return;
		// Referenced like a record's binding, or the sweep would free the slots before they are ready.
		it->second.pipeline.Move(tables.pipelineSlots, SlotReference::To(tables.pipelineSlots, a_pipeline));
		it->second.material.Move(tables.materialSlots, SlotReference::To(tables.materialSlots, a_material));
		NoteResidentTouched(a_slot);
	}

	void Coordinator::UnstageBinding(std::uint32_t a_slot)
	{
		const auto it = stagedBindings.find(a_slot);
		if (it == stagedBindings.end())
			return;
		it->second.pipeline.Drop(tables.pipelineSlots);
		it->second.material.Drop(tables.materialSlots);
		stagedBindings.erase(it);
		NoteResidentTouched(a_slot);
	}

	void Coordinator::KeepResidentsAlive()
	{
		DCLF_ZONE("CS.DCLF.Accumulate.KeepResidents");
		auto& counted = residentCounted;
		if (counted.size() < tables.objects.size())
			counted.resize(tables.objects.size());
		if (materialMembers.size() < tables.materials.size())
			materialMembers.resize(tables.materials.size(), 0);
		std::vector<std::uint32_t> pipelinesTouched, materialsTouched;
		auto keysOf = [&](std::uint32_t a_slot) {
			ResidentCounted keys;
			if (!IsResidentSlot(a_slot) || a_slot >= tables.objects.size())
				return keys;
			const auto& object = tables.objects[a_slot];
			keys.pipeline = object.pipelineIndex;
			keys.material = object.materialIndex;
			keys.geometry = a_slot < tables.objectGeometry.size() ? tables.objectGeometry[a_slot] : nullptr;
			keys.fading = residentFading[a_slot] != 0;
			return keys;
		};
		if (stagedCounted.size() < tables.objects.size())
			stagedCounted.resize(tables.objects.size());
		auto stagedKeysOf = [&](std::uint32_t a_slot) {
			ResidentCounted keys;
			if (const auto it = stagedBindings.find(a_slot); it != stagedBindings.end() && IsResidentSlot(a_slot))
				keys = { it->second.pipeline.slot, it->second.material.slot };
			return keys;
		};
		auto uncountIn = [&](SlotMembers& a_pipelines, ResidentCounted& a_was, std::uint32_t a_slot) {
			if (a_was.pipeline != ResidentCounted::kNone) {
				a_pipelines.Remove(a_was.pipeline, a_slot);
				pipelinesTouched.push_back(a_was.pipeline);
			}
			if (a_was.material != ResidentCounted::kNone && a_was.material < materialMembers.size()) {
				--materialMembers[a_was.material];
				materialsTouched.push_back(a_was.material);
			}
			a_was = {};
		};
		auto countIn = [&](SlotMembers& a_pipelines, ResidentCounted& a_counted, const ResidentCounted& a_keys, std::uint32_t a_slot) {
			if (a_keys.pipeline == ResidentCounted::kNone)
				return;
			a_pipelines.Add(a_keys.pipeline, a_slot);
			pipelinesTouched.push_back(a_keys.pipeline);
			++GrownTo(materialMembers, a_keys.material);
			materialsTouched.push_back(a_keys.material);
			a_counted = a_keys;
		};
		if (fadeCompanions.size() < tables.objects.size())
			fadeCompanions.resize(tables.objects.size());
		auto dropCompanion = [&](std::uint32_t a_slot) {
			auto& companion = fadeCompanions[a_slot];
			if (!companion)
				return;
			fadeCompanionMembers.Remove(companion.slot, a_slot);
			pipelinesTouched.push_back(companion.slot);
			companion.Drop(tables.pipelineSlots);
		};
		// Before the slot is recounted: a_was is what it was counted with, keysOf what it is bound to now.
		auto settleCompanion = [&](std::uint32_t a_slot, const ResidentCounted& a_was) {
			const ResidentCounted now = keysOf(a_slot);
			auto& companion = fadeCompanions[a_slot];
			if (now.pipeline == ResidentCounted::kNone || (a_was.pipeline != ResidentCounted::kNone && a_was.geometry != now.geometry)) {
				dropCompanion(a_slot);
				return;
			}
			if (a_was.pipeline == ResidentCounted::kNone || a_was.pipeline == now.pipeline)
				return;
			if (a_was.fading == now.fading) {
				// Rebound for another reason, such as a material change: the pipeline it left is no longer one of its own.
				if (companion.slot != now.pipeline)
					dropCompanion(a_slot);
				return;
			}
			// A switch into or out of its fade: the pipeline it left is its other one now.
			if (companion.slot == a_was.pipeline)
				return;
			dropCompanion(a_slot);
			companion.Move(tables.pipelineSlots, SlotReference::To(tables.pipelineSlots, a_was.pipeline));
			if (!companion)
				return;
			fadeCompanionMembers.Add(companion.slot, a_slot);
			pipelinesTouched.push_back(companion.slot);
		};
		auto uncount = [&](std::uint32_t a_slot) {
			uncountIn(pipelineMembers, counted[a_slot], a_slot);
			uncountIn(stagedPipelineMembers, stagedCounted[a_slot], a_slot);
		};
		auto count = [&](std::uint32_t a_slot) {
			countIn(pipelineMembers, counted[a_slot], keysOf(a_slot), a_slot);
			countIn(stagedPipelineMembers, stagedCounted[a_slot], stagedKeysOf(a_slot), a_slot);
		};
		if (residentMaintenanceDirty) {
			DCLF_ZONE("CS.DCLF.Accumulate.RebuildResidentMaintenance");
			counted.assign(tables.objects.size(), ResidentCounted{});
			stagedCounted.assign(tables.objects.size(), ResidentCounted{});
			stagedPipelineMembers.Clear();
			pipelineMembers.Clear();
			materialMembers.assign(tables.materials.size(), 0);
			tables.ClearUsed();
			for (const std::uint32_t slot : residents)
				count(slot);
			fadeCompanionMembers.Clear();
			for (const std::uint32_t slot : residents)
				if (slot < fadeCompanions.size() && fadeCompanions[slot]) {
					fadeCompanionMembers.Add(fadeCompanions[slot].slot, slot);
					pipelinesTouched.push_back(fadeCompanions[slot].slot);
				}
			for (const auto& [geometry, hold] : hiddenHolds)
				pipelinesTouched.push_back(hold.slot);
			residentMaintenanceDirty = false;
		} else {
			// Take all old keys out first, since a fade root can be freed and listed again for another node within the frame.
			SortUnique(residentsTouched);
			for (const std::uint32_t slot : residentsTouched)
				if (slot < counted.size()) {
					settleCompanion(slot, counted[slot]);
					uncount(slot);
				}
			for (const std::uint32_t slot : residentsTouched)
				if (slot < counted.size())
					count(slot);
		}
		residentsTouched.clear();
		pipelinesTouched.insert(pipelinesTouched.end(), joinMarkedPipelines.begin(), joinMarkedPipelines.end());
		pipelinesTouched.insert(pipelinesTouched.end(), hiddenHoldTouched.begin(), hiddenHoldTouched.end());
		hiddenHoldTouched.clear();
		auto heldHidden = [&](std::uint32_t a_pipeline) { return a_pipeline < hiddenHoldCount.size() && hiddenHoldCount[a_pipeline] != 0; };
		materialsTouched.insert(materialsTouched.end(), joinMarkedMaterials.begin(), joinMarkedMaterials.end());
		joinMarkedPipelines.clear();
		joinMarkedMaterials.clear();
		for (const std::uint32_t p : pipelinesTouched) {
			const bool used = pipelineMembers.Count(p) != 0 || stagedPipelineMembers.Count(p) != 0 || fadeCompanionMembers.Count(p) != 0 || heldHidden(p);
			tables.SetPipelineUsed(p, used);
		}
		for (const std::uint32_t m : materialsTouched)
			tables.SetMaterialUsed(m, m < materialMembers.size() && materialMembers[m] != 0);
	}

	RE::NiPointer<RE::NiAVObject> Coordinator::HeldFadeNode(std::uint32_t a_slot, const void* a_node)
	{
		const auto* geometry = a_slot < tables.objectGeometry.size() ? tables.objectGeometry[a_slot] : nullptr;
		const auto it = geometry ? tracked.find(const_cast<RE::BSGeometry*>(geometry)) : tracked.end();
		if (it != tracked.end() && it->second.fadeNodeRef.get() == a_node)
			return it->second.fadeNodeRef;
		if (it != tracked.end()) {
			HandBack(std::move(it->second.fadeNodeRef));
			if (AcquireFadeNode(it->second, a_node, "a listing"))
				return it->second.fadeNodeRef;
		}
		return nullptr;
	}
}
