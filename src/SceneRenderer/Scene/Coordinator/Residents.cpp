// The coordinator's residents on the scene lane: resident slots marked, dropped and kept alive, and fade nodes held for the slots' listings.

#include "Internal.h"
#include "Utils/Switches.h"
#include "Utils/Zones.h"

#include "SceneRenderer/EngineAccess/EngineAccess.h"

namespace SceneRenderer::Scene
{
	namespace
	{
		bool ResidencyTrace()
		{
			static const bool on = ::Switches::On("CS_DCLF_RESIDENCY_TRACE");
			return on;
		}

		std::string TraceName(const RE::NiAVObject* a_object)
		{
			std::string name;
			for (std::uint32_t depth = 0; a_object && depth < 4; ++depth, a_object = a_object->parent) {
				if (depth)
					name += " < ";
				name += a_object->name.c_str() ? a_object->name.c_str() : "?";
			}
			return name;
		}
	}

	void Coordinator::TraceResidentDrop(std::uint32_t a_slot, const char* a_why)
	{
		if (!ResidencyTrace())
			return;
		if (traceDrops.size() <= a_slot)
			traceDrops.resize(std::size_t(a_slot) + 1);
		auto& drop = traceDrops[a_slot];
		const auto* geometry = a_slot < tables.objectGeometry.size() ? tables.objectGeometry[a_slot] : nullptr;
		drop = { TraceName(geometry), a_why, geometry, a_slot, sceneFrame, true };
	}

	void Coordinator::HoldHiddenPipeline(const RE::BSGeometry* a_geometry, std::uint32_t a_slot)
	{
		if (!IsResidentSlot(a_slot) || a_slot >= tables.objects.size() || tables.IsLayer(a_slot))
			return;
		const std::uint32_t pipeline = tables.objects[a_slot].pipelineIndex;
		if (pipeline >= tables.pipelines.size())
			return;
		ReleaseHiddenHold(a_geometry);
		const HiddenHold hold{ pipeline, tables.pipelineSlots.Generation(pipeline) };
		hiddenHolds.emplace(a_geometry, hold);
		tables.pipelineSlots.AddRef(hold.pipeline, hold.generation);
		if (hiddenHoldCount.size() <= pipeline)
			hiddenHoldCount.resize(std::size_t(pipeline) + 1, 0);
		++hiddenHoldCount[pipeline];
		hiddenHoldTouched.push_back(pipeline);
	}

	void Coordinator::ReleaseHiddenHold(const RE::BSGeometry* a_geometry)
	{
		const auto it = hiddenHolds.find(a_geometry);
		if (it == hiddenHolds.end())
			return;
		const HiddenHold hold = it->second;
		hiddenHolds.erase(it);
		tables.pipelineSlots.Release(hold.pipeline, hold.generation);
		--hiddenHoldCount[hold.pipeline];
		hiddenHoldTouched.push_back(hold.pipeline);
	}

	void Coordinator::MarkResidentSlot(std::uint32_t a_slot, const ResidentPatch& a_patch)
	{
		NoteResidentTouched(a_slot);
		// Shown again: its own binding counts from here.
		if (!hiddenHolds.empty() && a_slot < tables.objectGeometry.size())
			ReleaseHiddenHold(tables.objectGeometry[a_slot]);
		if (residentPos.size() <= a_slot)
			residentPos.resize(std::max<std::size_t>(a_slot + 1, tables.objects.size()), kNotResident);
		ComponentsResident(a_slot);
		if (residentPos[a_slot] != kNotResident) {
			residentPatches[residentPos[a_slot]] = a_patch;
			return;
		}
		residentPos[a_slot] = static_cast<std::uint32_t>(residents.size());
		residents.push_back(a_slot);
		residentPatches.push_back(a_patch);
		if (a_slot < tables.residentSlot.size())
			tables.residentSlot[a_slot] = 1;
	}

	void Coordinator::DropResidentSlot(std::uint32_t a_slot, bool a_restore, const char* a_why)
	{
		if (!IsResidentSlot(a_slot))
			return;
		TraceResidentDrop(a_slot, a_why);
		NoteResidentTouched(a_slot);
		const std::uint32_t at = residentPos[a_slot];
		const std::uint32_t last = residents.back();
		residents[at] = last;
		residentPatches[at] = residentPatches.back();
		residentPos[last] = at;
		residents.pop_back();
		residentPatches.pop_back();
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
		const std::uint32_t partner = tables.IsLayer(a_slot) ? tables.layerBase[a_slot] : a_slot < tables.layerOf.size() ? tables.layerOf[a_slot] : kNoObjectSlot;
		if (partner != kNoObjectSlot)
			DropResidentSlot(partner, a_restore, a_why);
	}

	void Coordinator::ReleaseStagedReferences(const StagedBinding& a_staged)
	{
		tables.pipelineSlots.Release(a_staged.pipeline, a_staged.pipelineGeneration);
		tables.materialSlots.Release(a_staged.material, a_staged.materialGeneration);
	}

	void Coordinator::AddStagedReferences(const StagedBinding& a_staged)
	{
		tables.pipelineSlots.AddRef(a_staged.pipeline, a_staged.pipelineGeneration);
		tables.materialSlots.AddRef(a_staged.material, a_staged.materialGeneration);
	}

	void Coordinator::StageBinding(std::uint32_t a_slot, std::uint32_t a_pipeline, std::uint32_t a_material)
	{
		auto [it, fresh] = stagedBindings.try_emplace(a_slot);
		if (!fresh && it->second.pipeline == a_pipeline && it->second.material == a_material)
			return;
		if (!fresh)
			ReleaseStagedReferences(it->second);
		// Referenced like a record's binding, or the sweep would free the slots before they are ready.
		it->second = { a_pipeline, a_material, tables.pipelineSlots.Generation(a_pipeline), tables.materialSlots.Generation(a_material) };
		AddStagedReferences(it->second);
		NoteResidentTouched(a_slot);
	}

	void Coordinator::UnstageBinding(std::uint32_t a_slot)
	{
		const auto it = stagedBindings.find(a_slot);
		if (it == stagedBindings.end())
			return;
		ReleaseStagedReferences(it->second);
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
			keys.fading = residentPatches[residentPos[a_slot]].pass.hint == kFadingHint;
			return keys;
		};
		if (stagedCounted.size() < tables.objects.size())
			stagedCounted.resize(tables.objects.size());
		auto stagedKeysOf = [&](std::uint32_t a_slot) {
			ResidentCounted keys;
			if (const auto it = stagedBindings.find(a_slot); it != stagedBindings.end() && IsResidentSlot(a_slot))
				keys = { it->second.pipeline, it->second.material };
			return keys;
		};
		auto uncountIn = [&](SlotMembers& a_pipelines, ResidentCounted& a_was, std::uint32_t a_slot) {
			if (a_was.pipeline != ResidentCounted::kNone) {
				if (ResidencyTrace()) {
					if (traceLastUncounted.size() <= a_was.pipeline)
						traceLastUncounted.resize(std::size_t(a_was.pipeline) + 1, ~0u);
					traceLastUncounted[a_was.pipeline] = a_slot;
				}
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
			if (materialMembers.size() <= a_keys.material)
				materialMembers.resize(std::size_t(a_keys.material) + 1, 0);
			++materialMembers[a_keys.material];
			materialsTouched.push_back(a_keys.material);
			a_counted = a_keys;
		};
		if (fadeCompanions.size() < tables.objects.size())
			fadeCompanions.resize(tables.objects.size());
		auto dropCompanion = [&](std::uint32_t a_slot) {
			auto& companion = fadeCompanions[a_slot];
			if (companion.pipeline == ResidentCounted::kNone)
				return;
			fadeCompanionMembers.Remove(companion.pipeline, a_slot);
			pipelinesTouched.push_back(companion.pipeline);
			tables.pipelineSlots.Release(companion.pipeline, companion.generation);
			companion = {};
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
				if (companion.pipeline != now.pipeline)
					dropCompanion(a_slot);
				return;
			}
			// A switch into or out of its fade: the pipeline it left is its other one now.
			if (companion.pipeline == a_was.pipeline)
				return;
			dropCompanion(a_slot);
			companion = { a_was.pipeline, tables.pipelineSlots.Generation(a_was.pipeline) };
			tables.pipelineSlots.AddRef(companion.pipeline, companion.generation);
			fadeCompanionMembers.Add(companion.pipeline, a_slot);
			pipelinesTouched.push_back(companion.pipeline);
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
				if (slot < fadeCompanions.size() && fadeCompanions[slot].pipeline != ResidentCounted::kNone) {
					fadeCompanionMembers.Add(fadeCompanions[slot].pipeline, slot);
					pipelinesTouched.push_back(fadeCompanions[slot].pipeline);
				}
			for (const auto& [geometry, hold] : hiddenHolds)
				pipelinesTouched.push_back(hold.pipeline);
			ComponentsRecount(true, {});
			residentMaintenanceDirty = false;
		} else {
			// Take all old keys out first, since a fade root can be freed and listed again for another node within the frame.
			std::sort(residentsTouched.begin(), residentsTouched.end());
			residentsTouched.erase(std::unique(residentsTouched.begin(), residentsTouched.end()), residentsTouched.end());
			for (const std::uint32_t slot : residentsTouched)
				if (slot < counted.size()) {
					settleCompanion(slot, counted[slot]);
					uncount(slot);
				}
			for (const std::uint32_t slot : residentsTouched)
				if (slot < counted.size())
					count(slot);
			ComponentsRecount(false, residentsTouched);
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
			if (ResidencyTrace() && p < tables.pipelines.size() && (used ? traceLeft.contains(tables.pipelines[p]) : tables.PipelineUsed(p)))
				TracePipelineUse(p, used);
			tables.SetPipelineUsed(p, used);
		}
		for (const std::uint32_t m : materialsTouched)
			tables.SetMaterialUsed(m, m < materialMembers.size() && materialMembers[m] != 0);
		// A pipeline's lighting template is its first member's held property. A leaf update's property swap rewrites no slot, so it notes
		// the slot here to have its pipeline recounted.
		auto templateOf = [&](std::uint32_t a_pipeline) {
			const std::uint32_t slot = pipelineMembers.Count(a_pipeline)       ? pipelineMembers.First(a_pipeline) :
			                           stagedPipelineMembers.Count(a_pipeline) ? stagedPipelineMembers.First(a_pipeline) :
			                                                                     fadeCompanionMembers.First(a_pipeline);
			return slot != ~0u ? SlotProperty(slot) : nullptr;
		};
		for (const std::uint32_t p : pipelinesTouched)
			if ((pipelineMembers.Count(p) || stagedPipelineMembers.Count(p) || fadeCompanionMembers.Count(p)) && p < tables.geometryTemplate.size())
				tables.geometryTemplate[p] = templateOf(p);
	}

	void Coordinator::TracePipelineUse(std::uint32_t a_pipeline, bool a_used)
	{
		auto keyText = [](const PipelineKey& a_key) {
			return fmt::format("VS {:08X} PS {:08X} pass {:08X} raster {:08X}", a_key.vertexDescriptor, a_key.pixelDescriptor, a_key.passDescriptor, a_key.rasterFlags);
		};
		const PipelineKey& key = tables.pipelines[a_pipeline];
		if (!a_used) {
			const std::uint32_t object = a_pipeline < traceLastUncounted.size() ? traceLastUncounted[a_pipeline] : ~0u;
			const auto* geometry = object < tables.objectGeometry.size() ? tables.objectGeometry[object] : nullptr;
			ResidencyTraceLeave left;
			if (object != ~0u && IsResidentSlot(object)) {
				const auto now = tables.objects[object].pipelineIndex;
				left = { TraceName(geometry), now < tables.pipelines.size() ? "rekeyed to " + keyText(tables.pipelines[now]) : std::string("rekeyed"), geometry, object, sceneFrame, true };
			} else if (object < traceDrops.size() && traceDrops[object].valid && traceDrops[object].frame == sceneFrame)
				left = traceDrops[object];
			else
				left = { TraceName(geometry), "unstaged or unknown", geometry, object, sceneFrame, true };
			traceLeft.insert_or_assign(key, std::move(left));
			return;
		}
		const auto found = traceLeft.find(key);
		if (found == traceLeft.end())
			return;
		const auto left = std::move(found->second);
		traceLeft.erase(found);
		if (traceLogged >= 600)
			return;
		++traceLogged;
		const bool staged = pipelineMembers.Count(a_pipeline) == 0;
		const std::uint32_t object = staged ? stagedPipelineMembers.First(a_pipeline) : pipelineMembers.First(a_pipeline);
		const auto* geometry = object < tables.objectGeometry.size() ? tables.objectGeometry[object] : nullptr;
		logger::info("[DCLF] residency trace: {} back after {} scene frames; left with object {} '{}' ({}), back with object {} '{}' ({}{})", keyText(key),
			sceneFrame - left.frame, left.object, left.name, left.why, object, TraceName(geometry), staged ? "staged" : "resident",
			geometry == left.geometry ? ", same geometry" : "");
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
		++referenceStats.fadeRootsUnowned;
		return nullptr;
	}

	void NoteFadeRootUnmirrored()
	{
		Coordinator::Get().NoteFadeRootUnmirrored();
	}
}
