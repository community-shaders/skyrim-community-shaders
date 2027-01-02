// Who draws an object, decided by each pass's commit. Also the pass itself, its publication and the table snapshots. Scene lane.

#include "Internal.h"
#include "SceneRenderer/EngineAccess/SceneClock.h"
#include "Snapshot/Holders.h"
#include "Utils/Zones.h"

#include "RenderGraph/Async/Lanes.h"
#include "SceneRenderer/Extensions/ProgramFamilies.h"
#include "SceneRenderer/Extensions/ShadowViews.h"
#include "SceneRenderer/Extensions/Views.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelines.h"
#include "SceneRenderer/Observe/Observation.h"
#include "SceneRenderer/Render/Dropped.h"
#include "SceneRenderer/Render/IndirectDraws.h"
#include "SceneRenderer/Render/LoadHold.h"
#include "SceneRenderer/Settings/Toggles.h"

#include <algorithm>
#include <atomic>
#include <span>

namespace SceneRenderer::Scene
{
	std::uint32_t Coordinator::SetCapability()
	{
		std::uint32_t phases = kSetMain | IndirectDraws::Get().ShadowCapability();
		const auto& views = Extensions::Views();
		for (std::size_t v = 0; v < views.views.size(); ++v)
			if (views.views[v].phase && IndirectDraws::Get().ViewDrawable(Api::ViewSetAt(v)))
				phases |= views.views[v].phase;
		return phases;
	}

	std::uint8_t Coordinator::SetParticipation(std::uint32_t a_slot) const
	{
		const auto flags = tables.objects[a_slot].flags;
		if (!sceneBuilt || (flags & kObjectFree))
			return 0;
		// The first-person skeleton is in no world view. Its view draws no shadow-only objects and no decal groups (its decals are forward).
		if (const auto view = ViewRootOfSlot(a_slot); view != Api::kNoViewSet) {
			const auto p = tables.objects[a_slot].pipelineIndex;
			const bool forward = (flags & kObjectForward) && p < tables.pipelines.size() && RasterForward(tables.pipelines[p].rasterFlags);
			const bool drawable = !(flags & kObjectShadowOnly) && !ObjectDecalGroup(flags) && p < tables.pipelines.size() &&
			                      (forward || !((flags & kObjectForward) || Extensions::FamilyRules(tables.pipelines[p].rasterFlags).rootViewsForwardOnly));
			if (!(flags & kObjectShadowOnly) && ObjectDecalGroup(flags))
				NoteRootViewLeftOut(a_slot, "the first-person view draws no decal groups");
			return static_cast<std::uint8_t>((drawable ? Extensions::ViewEntryOf(view).phase : 0u) & setPhaseMask);
		}
		std::uint32_t phases = 0;
		if (!(flags & kObjectShadowOnly))
			phases |= kSetMain;
		if (const auto p = tables.objects[a_slot].pipelineIndex; !(flags & kObjectShadowOnly) && p < tables.pipelines.size() &&
																 LodLightingTechnique(tables.pipelines[p].passDescriptor))
			phases |= Extensions::Views().lodPhases;
		if (!(flags & kObjectNoShadow))
			phases |= kSetCaster | kSetCasterPoint;
		const auto& maps = Extensions::ShadowViewsSet().maps;
		if (a_slot < tables.occlusionTechnique[kOcclusionSky].size() && tables.occlusionTechnique[kOcclusionSky][a_slot])
			phases |= maps[kOcclusionSky].phase;
		if (a_slot < tables.occlusionTechnique[kOcclusionPrecipitation].size() && tables.occlusionTechnique[kOcclusionPrecipitation][a_slot])
			phases |= maps[kOcclusionPrecipitation].phase;
		return static_cast<std::uint8_t>(phases & setPhaseMask);
	}

	void Coordinator::NoteRootViewLeftOut(std::uint32_t a_slot, std::string_view a_reason) const
	{
		auto* geometry = tables.objectGeometry[a_slot];
		{
			std::scoped_lock guard(rootViewLeftOutLock);
			if (!rootViewLeftOut.insert(geometry).second)
				return;
		}
		const auto leaf = mirror.Leaf(geometry);
		NoteDropped(Extensions::ViewEntryOf(ViewRootOfSlot(a_slot)).shape.name, a_reason, leaf ? leaf.node->name.c_str() : "");
	}

	Api::ViewSetId Coordinator::ViewRootOfSlot(std::uint32_t a_slot) const
	{
		if (!FirstViewRoot() || a_slot >= tables.objectGeometry.size() || !tables.objectGeometry[a_slot])
			return Api::kNoViewSet;
		const auto entry = tracked.find(tables.objectGeometry[a_slot]);
		return entry != tracked.end() ? ViewRootOf(entry->second.categoryNode) : Api::kNoViewSet;
	}

	std::optional<WaitReason> Coordinator::MainWait(std::uint32_t a_slot) const
	{
		return MainWaitWith(a_slot, tables.objects[a_slot].pipelineIndex, tables.objects[a_slot].materialIndex);
	}

	std::optional<WaitReason> Coordinator::MainWaitWith(std::uint32_t a_slot, std::uint32_t a_pipeline, std::uint32_t a_material) const
	{
		// All a main draw reads. The build ahead draws every member and asks nothing of its own.
		const auto& object = tables.objects[a_slot];
		const std::uint32_t p = a_pipeline, m = a_material;
		if ((object.flags & kObjectNoBindings) || !PipelineDrawableIn(tables, lookups, p))
			return WaitReason::Pipeline;
		if (const std::uint32_t raster = tables.pipelines[p].rasterFlags; RasterRefraction(raster) && !(lookupsCatalog && lookupsCatalog->RefractionOf(raster).pipeline))
			return WaitReason::RefractionPipeline;
		if (m >= lookups.materials.size() || m >= tables.materialSlotKey.size() || !lookups.materials[m].resolved || lookups.materials[m].key != tables.materialSlotKey[m])
			return WaitReason::Material;
		const auto& family = Extensions::FamilyRules(tables.pipelines[p].rasterFlags);
		// A property can name a material of another shader's class, whose record the pipeline cannot read.
		if (tables.materials[m].kind != family.kind)
			return WaitReason::Material;
		if (tables.PassShadowMask(p) && lookups.shadowMask == Lookups::kNone)
			return WaitReason::ShadowMask;
		if (!lookups.samplersResolved || lookups.nullTexture == Lookups::kNone)
			return WaitReason::SharedLookups;
		if (const auto pass = tables.pipelines[p].passDescriptor; (pass & family.projectedPassBit) && (family.kind || LightingTechniqueOf(pass) != kLightingTechniqueHair))
			for (const auto index : lookups.projectedTextures)
				if (index == Lookups::kNone)
					return WaitReason::SharedLookups;
		if (object.geometryIndex >= tables.geometries.size() || !tables.geometries[object.geometryIndex].vertexAddress ||
			!tables.geometries[object.geometryIndex].indexAddress)
			return WaitReason::Geometry;
		if (!IndirectDraws::Get().FitsScene(tables, a_slot, false))
			return WaitReason::BufferGrowth;
		// One ordered slot per range it draws.
		if (const std::uint32_t group = ObjectDecalGroup(object.flags))
			if (a_slot >= tables.rangeOrdinal.size() || tables.rangeOrdinal[a_slot] >= tables.rangeCount[group - 1])
				return WaitReason::DecalSlot;
		return std::nullopt;
	}

	void Coordinator::QueueSet(std::uint32_t a_slot)
	{
		if (a_slot >= setQueueMark.size() || setQueueMark[a_slot])
			return;
		setQueueMark[a_slot] = 1;
		setQueue.push_back(a_slot);
	}

	void Coordinator::WriteSetPhases(std::uint32_t a_slot, std::uint8_t a_phases)
	{
		const std::uint8_t before = tables.setPhases[a_slot];
		if (before != a_phases) {
			// The main builds' GPU input. The shadow builds read the phases.
			tables.setPhases[a_slot] = a_phases;
			auto& flags = tables.objects[a_slot].flags;
			flags = (a_phases & kSetMain) ? (flags | kObjectMember) : (flags & ~kObjectMember);
			tables.NoteChange(a_slot, kChangeBindings);
		}
		// The set names a base by its geometry, also of a slot freed since. A layer goes with its base.
		const auto* was = setGeometry[a_slot];
		const auto* is = a_phases && !tables.IsLayer(a_slot) ? tables.objectGeometry[a_slot] : nullptr;
		if (before == a_phases && was == is)
			return;
		if (was && was != is)
			if (const auto owner = setMemberSlot.find(was); owner != setMemberSlot.end() && owner->second == a_slot) {
				setMemberSlot.erase(owner);
				claimedPhases.erase(was);
				setPhaseLog.Push(was);
			}
		if (is) {
			setMemberSlot.insert_or_assign(is, a_slot);
			claimedPhases.insert_or_assign(is, a_phases);
			setPhaseLog.Push(is);
		}
		setGeometry[a_slot] = is;
		setSnapshotDirty = setSnapshotDirty || was || is;
	}

	void Coordinator::LeaveSet(std::uint32_t a_slot, std::uint8_t a_lost, bool a_partner)
	{
		if (const std::uint8_t phases = PhasesIn(tables, a_slot); phases & a_lost) {
			a_lost = phases;
			WriteSetPhases(a_slot, 0);
			QueueSet(a_slot);
		}
		if (!a_partner || !(a_lost & kSetMain) || a_slot >= tables.objects.size())
			return;
		const std::uint32_t partner = tables.PartnerOf(a_slot);
		if (partner != kNoObjectSlot && partner < tables.objects.size())
			LeaveSet(partner, static_cast<std::uint8_t>(kSetMain | Extensions::Views().lodPhases), false);
	}

	void Coordinator::RefreshPending()
	{
		// Made whole only when a waiting slot was decided.
		if (!streamWaiting.empty())
			setPendingDirty = true;
		if (!std::exchange(setPendingDirty, false))
			return;
		PendingMap next;
		for (auto it = streamWaiting.begin(); it != streamWaiting.end();) {
			const auto found = tracked.find(const_cast<RE::BSGeometry*>(*it));
			if (found == tracked.end() || !found->second.streamWaiting || found->second.streamRefused) {
				it = streamWaiting.erase(it);
				continue;
			}
			if (sceneBuilt)
				if (const std::uint8_t phases = static_cast<std::uint8_t>(kCoreSetPhases & setPhaseMask))
					next.try_emplace(*it, phases);
			++it;
		}
		for (const std::uint32_t slot : setWaiting)
			if (const auto* geometry = tables.IsLayer(slot) ? nullptr : tables.objectGeometry[slot])
				if (const std::uint8_t phases = SetParticipation(slot))
					next.insert_or_assign(geometry, phases);
		if (next == setPending)
			return;
		setPending = std::move(next);
		setPendingChanged = true;
	}

	bool Coordinator::PublishClaims()
	{
		DCLF_ZONE("CS.DCLF.Scene.PublishClaims");
		RefreshPending();
		if (publicationClaims && !setSnapshotDirty && !setPendingChanged)
			return false;
		auto& entry = claimsPool[claimsPool.Take([](const auto&) { return std::uint64_t{ 0 }; }).index];
		auto& phases = entry.snapshot->phases;
		auto refresh = [&](const RE::BSGeometry* a_geometry) {
			if (const auto it = claimedPhases.find(a_geometry); it != claimedPhases.end())
				phases.insert_or_assign(a_geometry, it->second);
			else
				phases.erase(a_geometry);
		};
		if (entry.payload.Continues(setPhaseLog, 0)) {
			for (const auto* geometry : entry.payload.Unread(setPhaseLog))
				refresh(geometry);
		} else {
			phases = claimedPhases;
		}
		entry.payload.Restart(0);
		entry.payload.Advance(setPhaseLog);
		entry.snapshot->frame = sceneFrame;
		entry.snapshot->drawn = static_cast<std::uint8_t>(setPhaseMask);
		entry.snapshot->pending = setPending;
		entry.snapshot->vetoed = vetoed;
		entry.snapshot->ownHidden = mirror.Gated();
		setPendingChanged = false;
		publicationClaims = entry.snapshot;
		setSnapshotDirty = false;
		setPhaseLog.Trim(1u << 16);
		return true;
	}

	Coordinator::SlotDecision Coordinator::DecideSlot(std::uint32_t a_slot) const
	{
		// Claims are whole-object: all participating phases if ready for all, else none.
		SlotDecision d;
		const std::uint8_t phases = SetParticipation(a_slot);
		if (!phases)
			return d;
		auto waiting = [&](WaitReason a_why) {
			if (!d.wait)
				d.why = a_why;
			d.wait = true;
			d.cause |= WaitCauseOf(a_why);
		};
		auto mainReady = [&] {
			if (!IsResidentSlot(a_slot))
				return false;
			const auto why = MainWait(a_slot);
			if (why)
				waiting(*why);
			return !why;
		};
		// Shadow and occlusion phases draw from the record alone.
		bool ready = !(phases & kSetMain) || mainReady();
		const auto& views = Extensions::Views();
		for (std::uint32_t i = 0; i < views.decideCount; ++i) {
			const auto view = views.decideOrder[i];
			const auto& entry = Extensions::ViewEntryOf(view);
			if (!(phases & entry.phase))
				continue;
			// A first-person view draws with the main rows and bindings, plus its own pipelines.
			if (entry.membership == Api::ViewMembership::CategoryRoot && !mainReady()) {
				ready = false;
			} else if (!IndirectDraws::Get().ViewSlotReady(view, tables, lookups, lookupsCatalog.get(), a_slot)) {
				waiting(WaitReason::ReflectionPipeline);
				ready = false;
			}
		}
		const auto& shadowViews = Extensions::ShadowViewsSet();
		for (std::uint32_t r = 0; r < shadowViews.readinessCount; ++r) {
			const std::uint8_t phase = shadowViews.readinessOrder[r];
			if (const auto why = (phases & phase) ? IndirectDraws::Get().PhaseWait(tables, lookups, a_slot, phase) : std::nullopt) {
				waiting(*why);
				ready = false;
			}
		}
		if (ready)
			d.phases = phases;
		return d;
	}

	void Coordinator::CommitMembershipEvents()
	{
		const std::size_t objects = tables.objects.size();
		const std::uint32_t drawn = sceneBuilt ? SetCapability() : 0u;
		// New phases, new tables or a log the cursor cannot continue.
		const bool everything = drawn != setPhaseMask || !setCursor.Continues(tables.changeLog, tablesGeneration) || setGeometry.size() > objects;
		if (everything) {
			// A load that never finishes can resync hundreds of times a scene frame.
			constexpr std::uint32_t kLinesPerWindow = 8;
			constexpr std::uint32_t kWindowFrames = 600;
			static std::uint32_t logWindow = ~0u;
			static std::uint32_t linesInWindow = 0;
			static std::uint64_t skippedLines = 0;
			if (const std::uint32_t window = sceneFrame / kWindowFrames; window != logWindow) {
				logWindow = window;
				linesInWindow = 0;
			}
			if (linesInWindow < kLinesPerWindow) {
				++linesInWindow;
				logger::info("[DCLF] set resync at frame {} ({} objects, scene {}): {}{}", sceneFrame, objects, sceneBuilt ? "built" : "not built",
					drawn != setPhaseMask                                    ? fmt::format("phases {:#x} -> {:#x}", setPhaseMask, drawn) :
					!setCursor.Continues(tables.changeLog, tablesGeneration) ? std::string("new tables or a change log the cursor cannot read on") :
																			   std::string("fewer objects"),
					skippedLines ? fmt::format(" ({} lines skipped before this one)", skippedLines) : std::string());
				skippedLines = 0;
			} else {
				++skippedLines;
			}
		}
		setPhaseMask = drawn;
		if (everything) {
			setCursor.Restart(tablesGeneration);
			setGeometry.assign(objects, nullptr);
			setMemberSlot.clear();
			claimedPhases.clear();
			setPhaseLog.Invalidate();
			setSnapshotDirty = true;
			setWaitingMark.assign(objects, 0);
			setWaiting.clear();
			setPendingDirty = true;
			for (std::uint32_t slot = 0; slot < objects; ++slot)
				QueueSet(slot);
		} else {
			setGeometry.resize(objects, nullptr);
			constexpr std::uint32_t kSetCauses = kChangeBindings | kChangeMembership | kChangeGeometry | kChangeShadow | kChangeSkin;
			for (const auto& change : setCursor.Unread(tables.changeLog))
				if (change.causes & kSetCauses)
					QueueSet(change.slot);
		}
		setCursor.Advance(tables.changeLog);
	}

	void Coordinator::QueueMembersOfLostPipelines(const PipelineCatalog& a_last)
	{
		// The pipeline lane may release a key that the scene uses again meanwhile, and a new refraction target drops the refraction's pipelines.
		// A member without its pipeline is not drawn, so it waits as a new object would.
		const auto draws = [](const PipelineCatalog* a_catalog, const PipelineKey& a_key) {
			const auto* entry = a_catalog ? a_catalog->Find(a_key) : nullptr;
			return entry && entry->setIndex != PipelineCatalog::kNone && (!RasterRefraction(a_key.rasterFlags) || a_catalog->RefractionOf(a_key.rasterFlags).pipeline);
		};
		const auto& indirectDraws = IndirectDraws::Get();
		const std::size_t lists = std::min(pipelineMembers.lists.size(), tables.pipelines.size());
		for (std::size_t p = 0; p < lists; ++p) {
			const auto& members = pipelineMembers.lists[p];
			if (!members.empty() && ((draws(&a_last, tables.pipelines[p]) && !draws(lookupsCatalog.get(), tables.pipelines[p])) ||
										indirectDraws.ForwardPipelineLost(tables, a_last, lookupsCatalog.get(), p)))
				for (const std::uint32_t slot : members)
					QueueSet(slot);
		}
	}

	void Coordinator::CommitReadinessSources()
	{
		const std::array<std::uint64_t, kWaitSources> readiness{ (std::uint64_t(lookups.versionCounter) << 32) ^ lookups.generation, lookups.shadowGeneration,
			IndirectDraws::Get().SceneFitSerial() };
		std::uint8_t moved = 0;
		for (std::uint32_t source = 0; source < kWaitSources; ++source)
			if (readiness[source] != setReadiness[source]) {
				setReadiness[source] = readiness[source];
				moved |= std::uint8_t(1u << source);
			}
		// The forward views' and refraction's pipelines arrive in a new catalog without new lookups.
		if (lookupsCatalog != setReadinessCatalog) {
			if (setReadinessCatalog)
				QueueMembersOfLostPipelines(*setReadinessCatalog);
			setReadinessCatalog = lookupsCatalog;
			moved |= kWaitOther;
		}
		if (moved) {
			for (const std::uint32_t slot : setWaiting)
				if (setWaitCause[slot] & (moved | kWaitOther))
					QueueSet(slot);
			for (const auto& [slot, staged] : stagedBindings)
				bindRetry.push_back(slot);
		}
		// The fit can shrink too, so a member past it is decided again.
		if (moved & kWaitFit) {
			auto& draws = IndirectDraws::Get();
			const std::size_t objects = std::min(tables.setPhases.size(), tables.objects.size());
			for (std::uint32_t slot = 0; slot < objects; ++slot) {
				const std::uint8_t phases = tables.setPhases[slot];
				if (((phases & kSetMain) && !draws.FitsScene(tables, slot, false)) || ((phases & ~kSetMain) && !draws.FitsScene(tables, slot, true)))
					QueueSet(slot);
			}
		}
	}

	void Coordinator::CommitShadowModeRequeues()
	{
		// They may need pipelines a caster lacks. Read from the lane's lookups, never the render thread's.
		if (const std::uint64_t modes = lookups.shadowInputsSerial; modes != setShadowModes) {
			setShadowModes = modes;
			for (std::uint32_t slot = 0; slot < tables.setPhases.size(); ++slot)
				if (tables.setPhases[slot] & ~kSetMain)
					QueueSet(slot);
			for (const std::uint32_t slot : setWaiting)
				QueueSet(slot);
		}
	}

	void Coordinator::CommitApplySlot(std::uint32_t a_slot, std::uint8_t a_phases, bool a_wait)
	{
		const bool waited = std::exchange(setWaitingMark[a_slot], std::uint8_t{ a_wait }) != 0;
		if (a_wait && !waited)
			setWaiting.push_back(a_slot);
		setWaitingMoved |= a_wait != waited;
		setPendingDirty |= a_wait || waited;
		WriteSetPhases(a_slot, a_phases);
	}

	void Coordinator::CommitQueuedSlots(bool a_gatesLive)
	{
		auto decide = [&](std::uint32_t a_slot) {
			const SlotDecision decision = DecideSlot(a_slot);
			setWaitCause[a_slot] = decision.cause;
			if (decision.wait)
				setWaitWhy[a_slot] = static_cast<std::uint8_t>(decision.why);
			return decision;
		};
		// Gated incoming blocks hold their phases until the flip. Outgoing ones drop after it.
		auto apply = [&](std::uint32_t a_slot, const SlotDecision& a_decision) {
			CommitApplySlot(a_slot, a_gatesLive ? VetoedPhases(a_slot, a_decision.phases, a_decision.wait) : a_decision.phases, a_decision.wait);
		};
		for (const std::uint32_t slot : setQueue) {
			// A layer drawn without its base, or a base without its layer, looks wrong.
			const std::uint32_t partner = tables.PartnerOf(slot);
			SlotDecision decision = decide(slot);
			if (partner != kNoObjectSlot) {
				SlotDecision partnerDecision = decide(partner);
				if ((decision.phases ^ partnerDecision.phases) & kSetMain) {
					for (const std::uint32_t held : { slot, partner }) {
						if (!setWaitCause[held])
							setWaitWhy[held] = static_cast<std::uint8_t>(WaitReason::LayerPartner);
						setWaitCause[held] |= kWaitOther;
					}
					decision.phases = partnerDecision.phases = 0;
				}
				apply(partner, partnerDecision);
			}
			apply(slot, decision);
		}
	}

	void Coordinator::CommitComponentsSettle()
	{
		// Gates flip here and ride the publication. The vetoes they change apply before the claims are snapshotted.
		settling = true;
		ComponentsSettle(sceneBuilt);
		settling = false;
		for (const auto& [slot, phases] : settleApply)
			CommitApplySlot(slot, phases, false);
		settleApply.clear();
	}

	void Coordinator::CommitSet()
	{
		DCLF_ZONE("CS.DCLF.Scene.CommitSet");
		const std::size_t objects = tables.objects.size();
		setQueueMark.resize(objects, 0);
		setWaitingMark.resize(objects, 0);
		tables.setPhases.resize(objects, 0);
		setWaitCause.resize(objects, 0);
		setWaitWhy.resize(objects, 0);
		// A table reset leaves slots of the earlier tables queued.
		std::erase_if(setQueue, [&](std::uint32_t a_slot) { return a_slot >= objects; });
		const bool gatesLive = CommitLive();
		for (const std::uint32_t slot : requeued)
			QueueSet(slot);
		requeued.clear();

		CommitMembershipEvents();
		CommitReadinessSources();
		CommitShadowModeRequeues();
		// Whatever the joins rebound or dropped earlier in this pass is queued through LeaveSet and the change log.

		CommitQueuedSlots(gatesLive);
		if (gatesLive)
			CommitComponentsSettle();
		for (const std::uint32_t slot : setQueue)
			setQueueMark[slot] = 0;
		setQueue.clear();
		if (std::exchange(setWaitingMoved, false)) {
			std::erase_if(setWaiting, [&](std::uint32_t a_slot) { return !setWaitingMark[a_slot]; });
			SortUnique(setWaiting);
		}
	}

	std::uint8_t Coordinator::VetoedPhases(std::uint32_t a_slot, std::uint8_t a_phases, bool a_wait)
	{
		const auto* geometry = tables.objectGeometry[a_slot];
		const auto it = geometry ? tracked.find(const_cast<RE::BSGeometry*>(geometry)) : tracked.end();
		if (it == tracked.end())
			return a_phases;
		const std::uint8_t veto = it->second.veto;
		if (veto == Api::kVetoHold)
			return 0;
		if (veto != Api::kVetoObserve)
			return a_phases;
		if (observedSlots.size() < tables.objects.size())
			observedSlots.resize(tables.objects.size());
		auto& held = observedSlots[a_slot];
		held.geometry = geometry;
		held.phases = a_phases;
		held.ready = !a_wait && a_phases == SetParticipation(a_slot);
		return 0;
	}

	void Coordinator::CheckClaimsDrawable()
	{
		DCLF_ZONE("CS.DCLF.Scene.CheckClaimsDrawable");
		// Nothing writes the tables between the commit and this publication, so a claim they do not draw is a defect. The claim stands.
#if defined(CS_RELEASE_PROFILE)
		constexpr bool kJudgeMembers = false;
#else
		// What a member was admitted on must hold until it leaves, so each is judged again when a texture or pipeline moved.
		constexpr bool kJudgeMembers = true;
#endif
		auto check = [&](std::uint32_t a_slot) {
			const auto* geometry = a_slot < setGeometry.size() ? setGeometry[a_slot] : nullptr;
			if (!geometry)
				return;
			const auto claim = claimedPhases.find(geometry);
			const std::uint8_t claimed = claim != claimedPhases.end() ? claim->second : std::uint8_t{ 0 };
			const bool same = a_slot < tables.objects.size() && !(tables.objects[a_slot].flags & kObjectFree) && tables.objectGeometry[a_slot] == geometry;
			std::uint8_t drawn = 0;
			if (same) {
				const auto flags = tables.objects[a_slot].flags;
				auto& draws = IndirectDraws::Get();
				const bool bound = !(flags & kObjectNoBindings) && draws.FitsScene(tables, a_slot, false) && !(kJudgeMembers && MainWait(a_slot));
				const bool main = (flags & kObjectMember) && bound;
				// A first-person member draws with main bindings but has no kObjectMember.
				const auto& views = Extensions::Views();
				const auto root = static_cast<std::uint8_t>(tables.setPhases[a_slot] & views.rootPhases);
				const bool rootMember = root && bound;
				const std::uint8_t others = draws.FitsScene(tables, a_slot, true) ? static_cast<std::uint8_t>(tables.setPhases[a_slot] & ~(kSetMain | views.phases)) : 0;
				drawn = static_cast<std::uint8_t>((main ? (kSetMain | views.lodPhases) : 0u) | (rootMember ? root : 0u) | others);
			}
			if (!(claimed & ~drawn))
				return;
			if (undrawnClaims++ == 0)
				undrawnFirst = fmt::format("slot {} claimed {:#x}, its record draws {:#x}{}", a_slot, claimed, drawn, same ? "" : " (slot freed or reassigned)");
		};
		const bool lookupsMoved = kJudgeMembers && std::exchange(claimCheckLookups, lookups.generation) != lookups.generation;
		if (!lookupsMoved && claimCheckCursor.Continues(tables.changeLog, tablesGeneration)) {
			for (const auto& change : claimCheckCursor.Unread(tables.changeLog))
				check(change.slot);
		} else {
			for (std::uint32_t slot = 0; slot < setGeometry.size(); ++slot)
				check(slot);
		}
		claimCheckCursor.Restart(tablesGeneration);
		claimCheckCursor.Advance(tables.changeLog);
	}

	namespace
	{
		/** @brief For texture streaming. */
		org::async::PublishedValue<const PublishedScene>& LatestScene()
		{
			static org::async::PublishedValue<const PublishedScene> scene;
			return scene;
		}
	}

	void Coordinator::PublishScene()
	{
		DCLF_ZONE("CS.DCLF.Scene.PublishScene");
		// A pass whose only changes are frame deltas publishes the last tables again, and the snapshot builder reposts the last snapshot.
		const bool claimsMoved = PublishClaims();
		CheckClaimsDrawable();
		const bool deltasOnly = !claimsMoved && publishedKey && !publishForced && publishedTables && componentSeedRequests.empty() &&
		                        !tables.ClassMemberChangesPending() && componentDeltaRequests.empty() && CurrentPublishKey() == publishedKey;
		// A second resolve here could take a newer catalog than the commit judged.
		PublicationDeltas deltas;
		{
			DCLF_ZONE("CS.DCLF.Scene.TakeDeltas");
			TakeDeltas(deltas);
		}
		if (!deltasOnly)
			PublishTables();
		PublishLookups();
		DCLF_ZONE_NAMED(postSnapshotZone, "CS.DCLF.Scene.PostSnapshotWork", true);
		auto publication = std::make_shared<ScenePublication>();
		publication->sequence = ++publicationSequence;
		publication->commitFrame = sceneFrame;
		publication->mapHidesWorld = verdictMapHides;
		publication->tablesGeneration = tablesGeneration;
		publication->tables = publishedTables;
		publication->retirementHold = publishedRetirement;
		publication->claims = publicationClaims;
		// Read by a load's hold.
		publication->built = sceneBuilt;
		for (const std::uint32_t slot : setWaiting)
			++publication->waiting[setWaitWhy[slot]];
		if (!LoadHold::Active()) {
			publishedTracked = nullptr;
		} else if (!publishedTracked || publishedTrackedLayout != trackedLayout) {
			DCLF_ZONE("CS.DCLF.Scene.PublishTracked");
			auto copy = std::make_shared<SceneCoverage::Tracked>();
			copy->reserve(tracked.size());
			for (const auto& [geometry, entry] : tracked)
				copy->insert(geometry);
			publishedTracked = std::move(copy);
			publishedTrackedLayout = trackedLayout;
		}
		publication->tracked = publishedTracked;
		publication->lookups = publishedLookups;
		LatestScene().Publish(std::make_shared<const PublishedScene>(PublishedScene{ publication->tables, publication->lookups }));
		publication->catalog = publishedCatalog;
		publication->entryRoots = entryRoots;
		++pumpStats.published;
		// Deltas first, so whoever adopts the publication finds its node on the log.
		deltas.publication = publication->sequence;
		deltas.stamp = passWorld;
		channels.publicationLog.Append(std::move(deltas));
		IndirectDraws::Get().PostSnapshotWork(std::move(publication), passWorld);
	}

	void Coordinator::TakeDeltas(PublicationDeltas& a_deltas)
	{
		for (auto& plan : placementPlansReady)
			a_deltas.plans.push_back(std::move(plan));
		placementPlansReady.clear();
		a_deltas.shading = std::exchange(shadingNamed, {});
		a_deltas.componentSeeds = std::exchange(componentSeedRequests, {});
		a_deltas.retiredImports = std::exchange(retiredImports, {});
		for (std::size_t c = 0; c < a_deltas.classMembers.size(); ++c)
			a_deltas.classMembers[c] = std::exchange(tables.classMembers[c].changes, {});
		// The LOD gates' observers read the pending flips before the deltas are taken.
		ComponentsPublished();
		a_deltas.componentDeltas = std::exchange(componentDeltaRequests, {});
	}

	void Coordinator::TakeFrameInputs()
	{
		DCLF_ZONE("CS.DCLF.Scene.TakeFrameInputs");
		if (!channels.frameInputs.TakeInto(sceneInputs))
			return;
		passTookFrameInputs = true;
		sceneFrame = sceneInputs.frame;
		if (sceneInputs.verdictsGeneration != verdictsApplied) {
			verdictsApplied = sceneInputs.verdictsGeneration;
			InvalidateVerdicts();
		}
	}

	void Coordinator::TakeCoordinatorInputs()
	{
		DCLF_ZONE("CS.DCLF.Scene.TakeCoordinatorInputs");
		tables.families.TakeSent();
		// A scene that stands still publishes nothing, so it would never bring what was just asked for.
		if (LoadHold::Active() && !publishedTracked)
			publishForced = true;
	}

	void Coordinator::PublishIfDue()
	{
		// The builder would only replace a publication it has not taken, so the changes ride the next one.
		DCLF_ZONE("CS.DCLF.Scene.Publish");
		// The frame side let go of the last world's publication, so a new world needs one even when nothing changed.
		if (passWorld != publishedWorld && ::Snapshot::Holders::Current(passWorld))
			publishForced = true;
		bool needed = false;
		{
			DCLF_ZONE("CS.DCLF.Scene.PublicationNeeded");
			needed = PublicationNeeded();
		}
		if (needed && PublicationDue()) {
			PublishScene();
			NotePublished();
		}
	}

	void Coordinator::RunSceneWork()
	{
		{
			DCLF_ZONE("CS.DCLF.Scene.TakeSceneFit");
			IndirectDraws::Get().TakeSceneFit();
		}
		++passSerial;
		passWorld = ::Snapshot::Holders::WorldStamp();
		{
			DCLF_ZONE("CS.DCLF.Scene.DropReturnedPublications");
			channels.retiredPublications.Drop();
		}
		RecycleRetired();
		RefreshIdleTables();
		// While DCLF is not running a pass applies events only, so the tracked set is current when it resumes.
		const bool full = passesFull.load(std::memory_order_acquire);
		if (full) {
			TakeCoordinatorInputs();
			DCLF_ZONE("CS.DCLF.Scene.TakeAccumulateInputs");
			TakeAccumulateInputs();
		}
		{
			DCLF_ZONE("CS.DCLF.Scene.TakeCategoryCapture");
			TakeCategoryCapture();
		}
		{
			// Before the tracker's stack, since an outcome is posted after its gate's events. A load screen's batch carries them unapplied.
			DCLF_ZONE("CS.DCLF.Scene.TakeGateOutcomes");
			ComponentsTake();
		}
		{
			auto batch = CollectEvents();
			{
				DCLF_ZONE("CS.DCLF.Scene.ApplyEvents");
				ApplyEvents(std::move(batch));
			}
			DCLF_ZONE("CS.DCLF.Scene.ApplyGateOutcomes");
			ComponentsBatchApplied();
		}
		// Out of the world no frame runs the walk that frees slots, and no publication takes the open batch. The first pass after the end resets
		// the tables as at a load and closes the batch, which goes once the frame side let go of the earlier publications.
		if (LeftWorld()) {
			::Snapshot::Holders::RunEnds(::Snapshot::Holders::Side::SceneLane);
			// The frame side returns the publications it held and then wakes a pass. Each batch returns as the last publication that may name it
			// goes. Its leases go now, since no epoch runs.
			channels.retiredPublications.Drop();
			CloseLeftWorldRetirement();
			retiredImports.clear();
		}
		if (!full)
			return;
		{
			DCLF_ZONE("CS.DCLF.Scene.RefreshTechniqueFrame");
			RefreshTechniqueFrame();
		}
		RefreshMaterialRecords();
		{
			DCLF_ZONE("CS.DCLF.Scene.Walk");
			ClassifyObjects();
		}
		{
			DCLF_ZONE("CS.DCLF.Scene.Joins");
			{
				DCLF_ZONE("CS.DCLF.Scene.Accumulate");
				BindObjects();
			}
			UpdateMaterialBindings();
			UpdateSharedBindings();
			// One resolve a pass, which the commit judges by and the publication carries.
			ResolveLookups();
		}
		{
			// After the joins, whose leaves and writes are on the change log it reads.
			DCLF_ZONE("CS.DCLF.Scene.Commit");
			CommitSet();
		}
		PublishIfDue();
		{
			DCLF_ZONE("CS.DCLF.Scene.EndSceneFrame");
			DCLF::Diagnostics::Notify<DCLF::Diagnostics::ScenePoint::MirrorCheckPoint>();
		}
		PublishEffectData();
		// Out of the world the open batch and the plans would keep what the pass retired or planned through the menu.
		if (LeftWorld()) {
			DropLeftWorldPlans();
			DropLeftWorldNames(false);
			CloseLeftWorldRetirement();
			// No publication is due here, so the events' wait for one is no delay to report.
		}
	}

	void Coordinator::EndWorldTables()
	{
		ResetSlotTables();
		ReleaseWorldTables();
		DropLeftWorldPlans();
		DropLeftWorldNames(true);
		for (auto& [key, shape] : effectDataShapes)
			HandBack(std::move(shape));
		effectDataShapes.clear();
		effectDataShapesChanged = true;
	}

	void Coordinator::DropLeftWorldPlans()
	{
		// No publication takes the plans now, and their items hold the world's geometries and roots. The next world's first plan is a reset.
		if (placementPlan)
			retirement.Open().owners.push_back(std::exchange(placementPlan, nullptr));
		for (auto& plan : placementPlansReady)
			retirement.Open().owners.push_back(std::move(plan));
		placementPlansReady.clear();
		placementDirty = true;
	}

	void Coordinator::DropLeftWorldNames(bool a_all)
	{
		auto dropped = std::make_shared<PublicationDeltas>();
		// Keeps the order, since a slot's later item wins.
		const auto drop = [a_all](auto& a_items, auto& a_dropped, auto&& a_present) {
			std::size_t kept = 0;
			for (std::size_t i = 0; i < a_items.size(); ++i) {
				if (a_all || !a_present(a_items[i]))
					a_dropped.push_back(std::move(a_items[i]));
				else if (kept++ != i)
					a_items[kept - 1] = std::move(a_items[i]);
			}
			a_items.resize(kept);
		};
		drop(shadingNamed, dropped->shading, [this](const ShadingItem& a_item) { return tracked.contains(a_item.geometry.get()); });
		auto& seeds = dropped->componentSeeds.emplace_back();
		for (auto& requests : componentSeedRequests)
			drop(requests, seeds, [this](const FadeSeedItem& a_seed) { return mirror.Node(a_seed.node.get()) != nullptr; });
		if (a_all)
			componentSeedRequests.clear();
		if (!dropped->shading.empty() || !seeds.empty())
			retirement.Open().owners.push_back(std::move(dropped));
	}

	void Coordinator::CloseLeftWorldRetirement()
	{
		RetireIntoChain();
		if (!retirement.Open().Empty()) {
			publishedRetirement = std::make_shared<const RetirementNode>(retirement.Publish(), publishedTables ? publishedTables->holds : nullptr);
		}
		RecycleRetired();
	}

	void Coordinator::ResolveLookups()
	{
		DCLF_ZONE("CS.DCLF.Scene.ResolveLookups");
		VersionMaterialBindings();
		if (auto catalog = DrawPipelines::Get().TakeCatalog())
			lookupsCatalog = std::move(catalog);
		IndirectDraws::Get().ResolveLookups(tables, lookupsCatalog.get(), lookups, lookupsResolve);
	}

	void Coordinator::PublishLookups()
	{
		DCLF_ZONE("CS.DCLF.Scene.PublishLookups");
		// The lookups' indices name this catalog's set version. In a later one a set index can name another key, once its key was released.
		publishedCatalog = lookupsCatalog;
		const auto key = lookups.ChangeKey();
		if (publishedLookups && key == publishedLookupsKey)
			return;
		publishedLookups = lookups.Snapshot();
		publishedLookupsKey = key;
	}

	void Coordinator::ResetLookups()
	{
		// Generations move past the old instance and versions continue. Publications holding the old instance keep it until released.
		const auto lookupGeneration = lookups.generation;
		const auto shadowGeneration = lookups.shadowGeneration;
		const auto lookupVersion = lookups.versionCounter;
		lookups = Lookups{};
		lookups.generation = lookupGeneration + 1;
		lookups.shadowGeneration = shadowGeneration + 1;
		lookups.versionCounter = lookupVersion;
		lookupsResolve = {};
	}

	void Coordinator::RetireIntoChain()
	{
		auto& batch = retirement.Open();
		batch.slots.insert(batch.slots.end(), tables.retiring.begin(), tables.retiring.end());
		tables.retiring.clear();
		const std::uint32_t epoch = tables.slotEpoch;
		tables.geometrySlots.TakeRetiring([&](std::uint32_t a_slot, std::uint32_t a_generation) { batch.slots.push_back({ Tables::kRetiredGeometrySlot, 0, a_slot, a_generation, epoch }); });
		tables.materialSlots.TakeRetiring([&](std::uint32_t a_slot, std::uint32_t a_generation) { batch.slots.push_back({ Tables::kRetiredMaterialSlot, 0, a_slot, a_generation, epoch }); });
		tables.pipelineSlots.TakeRetiring([&](std::uint32_t a_slot, std::uint32_t a_generation) { batch.slots.push_back({ Tables::kRetiredPipelineSlot, 0, a_slot, a_generation, epoch }); });
	}

	void Coordinator::RecycleRetired()
	{
		DCLF_ZONE("CS.DCLF.Scene.RecycleRetired");
		(void)retirement.Drain([&](RetiredBatch&& a_batch) {
			for (const auto& retired : a_batch.slots) {
				const std::uint32_t slot = retired.slot;
				if (retired.epoch != tables.slotEpoch)
					continue;
				switch (retired.kind) {
				case Tables::kRetiredObject:
					if (tables.objectsRetiring)
						--tables.objectsRetiring;
					if (slot < tables.objects.size() && !tables.objectGeometry[slot])
						tables.objectFree.push_back(slot);
					break;
				case Tables::kRetiredFamilyRow:
					tables.families.Recycle(retired.extra, slot);
					break;
				case Tables::kRetiredExtras:
					tables.extraFree.push_back(slot);
					break;
				case Tables::kRetiredBones:
					tables.ReturnBones(slot, retired.extra);
					break;
				case Tables::kRetiredStreamRow:
					tables.streamRowFree.push_back(slot);
					break;
				case Tables::kRetiredMaterialLookup:
					RetireMaterialBinding(slot);
					break;
				case Tables::kRetiredGeometrySlot:
					tables.geometrySlots.Recycle(slot, retired.extra);
					break;
				case Tables::kRetiredMaterialSlot:
					tables.materialSlots.Recycle(slot, retired.extra);
					break;
				case Tables::kRetiredPipelineSlot:
					tables.pipelineSlots.Recycle(slot, retired.extra);
					break;
				case Tables::kRetiredComponentRange:
					ComponentRecycled(retired.owner, slot, retired.extra);
					break;
				}
			}
			for (auto& owner : a_batch.imports)
				retiredImports.push_back(std::move(owner));
			for (auto& owner : a_batch.owners)
				Snapshot::Retire::PushOwner(std::move(owner));
			Snapshot::Retire::ReleaseAll(std::move(a_batch.references), std::move(a_batch.plain));
		});
		// Past the last slot alive or retiring nothing names a pipeline slot. Every GPU table sized from the columns is cut with them.
		if (const auto top = tables.pipelineSlots.TrimTop(); top < tables.pipelines.size()) {
			tables.PipelineColumns([top](auto& a_column, auto&&...) { a_column.erase(a_column.begin() + static_cast<std::ptrdiff_t>(top), a_column.end()); });
			tables.TrimPipelineUsed(static_cast<std::uint32_t>(top));
			tables.NotePipelinesWrite();
		}
	}

	namespace
	{
		// A replayed slot copies a column only when a cause it was noted with covers it. A publication-log slot takes every column.
		template <class Right, class Column>
		void ForLoggedColumns(SceneTables& a_left, Right& a_right, Column&& a_column)
		{
			a_column(a_left.objects, a_right.objects, kChangeAll);
			a_column(a_left.draws, a_right.draws, kChangeAll);
			a_column(a_left.ancestorValue, a_right.ancestorValue, kChangeAncestorValue);
			a_column(a_left.listedRoot, a_right.listedRoot, kChangeAll);
			a_column(a_left.hasFadeNode, a_right.hasFadeNode, kChangeAll);
			a_column(a_left.extraOffset, a_right.extraOffset, kChangeExtras);
			a_column(a_left.objectGeometry, a_right.objectGeometry, kChangeAll);
			a_column(a_left.objectIdentity, a_right.objectIdentity, kChangeAll);
			a_column(a_left.shadowDiffuse, a_right.shadowDiffuse, kChangeShadow);
			a_column(a_left.shadowMaterial, a_right.shadowMaterial, kChangeShadow);
			a_column(a_left.fadeDistance, a_right.fadeDistance, kChangeAll);
			a_column(a_left.featureBits, a_right.featureBits, kChangeAll);
			a_column(a_left.boneOffset, a_right.boneOffset, kChangeSkin);
			a_column(a_left.boneRows, a_right.boneRows, kChangeSkin);
			a_column(a_left.shadowTechnique, a_right.shadowTechnique, kChangeShadow);
			for (std::uint32_t v = 0; v < kOcclusionViews; ++v)
				a_column(a_left.occlusionTechnique[v], a_right.occlusionTechnique[v], kChangeShadow);
			a_column(a_left.streamRow, a_right.streamRow, kChangeAll);
			a_column(a_left.sceneFlags, a_right.sceneFlags, kChangeAll);
			a_column(a_left.drawnRanges, a_right.drawnRanges, kChangeSkin);
			// Residency is written ahead of the accumulate phase's snapshot, so any cause.
			a_column(a_left.residentSlot, a_right.residentSlot, kChangeAll);
		}

		template <class Right, class Column>
		void ForSidedColumns(SceneTables& a_left, Right& a_right, Column&& a_column)
		{
			a_column(a_left.setPhases, a_right.setPhases, std::uint8_t{ 0 });
			a_column(a_left.rangeOrdinal, a_right.rangeOrdinal, ~0u);
			a_column(a_left.layerBase, a_right.layerBase, kNoObjectSlot);
			a_column(a_left.layerOf, a_right.layerOf, kNoObjectSlot);
		}

		template <class Column>
		void ForGeometryColumns(SceneTables& a_left, const SceneTables& a_right, Column&& a_column)
		{
			a_column(a_left.geometries, a_right.geometries);
			a_column(a_left.geometryImports, a_right.geometryImports);
			a_column(a_left.geometryLayerKey, a_right.geometryLayerKey);
		}

		/** @brief What a pooled snapshot takes from the tables' logs, from where its own copies of them end. The rest is copied whole. */
		struct TablesReplayPlan
		{
			bool objects = false, materials = false, extras = false, geometry = false;
			bool samePipelines = false;
		};

		TablesReplayPlan PlanTablesReplay(const SceneTables& a_snapshot, const SceneTables& a_tables)
		{
			const auto reaches = [](const auto& a_tablesLog, const auto& a_snapshotLog) {
				return a_tablesLog.Readable(a_snapshotLog.End()) && a_snapshotLog.base <= a_tablesLog.base;
			};
			TablesReplayPlan plan;
			plan.objects = reaches(a_tables.changeLog, a_snapshot.changeLog) && reaches(a_tables.publicationLog, a_snapshot.publicationLog) &&
			               a_snapshot.objects.size() <= a_tables.objects.size();
			plan.materials = reaches(a_tables.materialLog, a_snapshot.materialLog) && a_snapshot.materials.size() <= a_tables.materials.size();
			plan.extras = reaches(a_tables.extrasBlockLog, a_snapshot.extrasBlockLog) && a_snapshot.extraRows.size() <= a_tables.extraRows.size();
			plan.geometry = reaches(a_tables.geometryLog, a_snapshot.geometryLog) && a_snapshot.geometries.size() <= a_tables.geometries.size();
			plan.samePipelines = a_snapshot.pipelinesStamp == a_tables.pipelinesStamp;
			return plan;
		}

		/** @brief The slots under a_count that a_log names from a_position on, each once and in order. */
		std::vector<std::uint32_t> SlotsNamed(const SharedEventLog<std::uint32_t>& a_log, std::uint64_t a_position, std::size_t a_count)
		{
			std::vector<std::uint32_t> slots;
			for (const std::uint32_t slot : a_log.From(a_position))
				if (slot < a_count)
					slots.push_back(slot);
			SortUnique(slots);
			return slots;
		}

		struct ReplaySlots
		{
			std::vector<std::uint32_t> slots;   // in order
			std::vector<std::uint32_t> causes;  // by slot, 0 for one not named
		};

		/** @brief Also grows the object columns to the tables'. */
		ReplaySlots NameReplaySlots(SceneTables& a_snapshot, const SceneTables& a_tables)
		{
			const std::size_t objectSlots = a_tables.objects.size();
			a_snapshot.GrowObjects(objectSlots);
			ForSidedColumns(a_snapshot, a_tables, [](auto& a_to, const auto& a_from, auto a_initial) { a_to.resize(a_from.size(), a_initial); });
			ReplaySlots replay;
			replay.causes.resize(objectSlots, 0);
			auto name = [&](std::uint32_t a_slot, std::uint32_t a_causes) {
				if (a_slot >= objectSlots)
					return;
				if (!replay.causes[a_slot])
					replay.slots.push_back(a_slot);
				replay.causes[a_slot] |= a_causes;
			};
			for (const auto& change : a_tables.changeLog.From(a_snapshot.changeLog.End()))
				name(change.slot, change.causes ? change.causes : kChangeAll);
			for (const std::uint32_t slot : a_tables.publicationLog.From(a_snapshot.publicationLog.End()))
				name(slot, kChangeAll);
			std::sort(replay.slots.begin(), replay.slots.end());
			return replay;
		}

		/** @brief Copies the entries of a_slots, which are in order, that a_keep takes, by runs. */
		template <class Values, class Keep>
		void CopyRuns(Values& a_to, const Values& a_from, std::span<const std::uint32_t> a_slots, Keep&& a_keep)
		{
			const std::size_t limit = (std::min)(a_to.size(), a_from.size());
			std::size_t runBegin = 0, runEnd = 0;
			auto flush = [&] {
				if (runEnd > runBegin)
					std::copy(a_from.begin() + std::ptrdiff_t(runBegin), a_from.begin() + std::ptrdiff_t(runEnd), a_to.begin() + std::ptrdiff_t(runBegin));
			};
			for (const std::uint32_t slot : a_slots) {
				if (slot >= limit)
					break;
				if (!a_keep(slot))
					continue;
				if (slot != runEnd) {
					flush();
					runBegin = slot;
				}
				runEnd = std::size_t(slot) + 1;
			}
			flush();
		}

		/** @brief a_pool: a large replay is spread over the pool. Only a scene pass may ask, since ParallelFor waits. */
		void ReplayColumns(SceneTables& a_snapshot, const SceneTables& a_tables, const ReplaySlots& a_objects, std::span<const std::uint32_t> a_materials, bool a_pool)
		{
			constexpr std::size_t kMinSlots = 96, kMinMaterials = 24;
			// A material record is about 2.4 KB.
			constexpr std::size_t kMaterialGrain = 32;
			// Each job writes only its own column or record range of a snapshot only the pool holds, and reads tables nothing writes meanwhile.
			std::size_t columnJobs = 0;
			if (!a_objects.slots.empty()) {
				ForLoggedColumns(a_snapshot, a_tables, [&](auto&, auto&, std::uint32_t) { ++columnJobs; });
				ForSidedColumns(a_snapshot, a_tables, [&](auto&, auto&, auto) { ++columnJobs; });
			}
			const std::size_t jobs = columnJobs + (a_materials.size() + kMaterialGrain - 1) / kMaterialGrain;
			auto job = [&](std::size_t a_job) {
				if (a_job < columnJobs) {
					std::size_t at = 0;
					auto column = [&](auto& a_to, const auto& a_from, std::uint32_t a_gate) {
						if (at++ == a_job)
							CopyRuns(a_to, a_from, a_objects.slots, [&](std::uint32_t a_slot) { return (a_objects.causes[a_slot] & a_gate) != 0; });
					};
					ForLoggedColumns(a_snapshot, a_tables, column);
					ForSidedColumns(a_snapshot, a_tables, [&](auto& a_to, const auto& a_from, auto) { column(a_to, a_from, kChangeAll); });
					return;
				}
				const std::size_t begin = (a_job - columnJobs) * kMaterialGrain;
				const auto range = a_materials.subspan(begin, (std::min)(kMaterialGrain, a_materials.size() - begin));
				auto all = [](std::uint32_t) { return true; };
				CopyRuns(a_snapshot.materials, a_tables.materials, range, all);
				CopyRuns(a_snapshot.materialVersion, a_tables.materialVersion, range, all);
				CopyRuns(a_snapshot.materialTenancy, a_tables.materialTenancy, range, all);
			};
			auto run = [&](std::size_t a_begin, std::size_t a_end) {
				DCLF_ZONE("CS.DCLF.Scene.PublishTables.Shards");
				for (std::size_t j = a_begin; j < a_end; ++j)
					job(j);
			};
			if (a_pool && jobs >= 2 && (a_objects.slots.size() >= kMinSlots || a_materials.size() >= kMinMaterials))
				::RenderGraph::Frame::SharedExecutor().ParallelFor("CS.DCLF.Scene.PublishTables.Replay", jobs, 1, run);
			else if (jobs)
				run(0, jobs);
		}

		/** @brief Replays the objects, materials and extras that a_plan names. */
		void ReplayTables(SceneTables& a_snapshot, const SceneTables& a_tables, const TablesReplayPlan& a_plan, bool a_pool)
		{
			ReplaySlots objects;
			std::vector<std::uint32_t> materials;
			if (a_plan.objects)
				objects = NameReplaySlots(a_snapshot, a_tables);
			if (a_plan.materials) {
				// A grown slot's version is 0 until its first write, which the log names.
				const std::size_t materialCount = a_tables.materials.size();
				a_snapshot.materials.resize(materialCount);
				a_snapshot.materialVersion.resize(materialCount, 0);
				a_snapshot.materialTenancy.resize(materialCount, 0);
				materials = SlotsNamed(a_tables.materialLog, a_snapshot.materialLog.End(), materialCount);
			}
			ReplayColumns(a_snapshot, a_tables, objects, materials, a_pool);
			if (a_plan.objects) {
				// A layer's write notes only the layer, so the other end is copied too.
				for (const std::uint32_t slot : objects.slots)
					if (const std::uint32_t end = a_tables.PartnerOf(slot); end < a_tables.objects.size()) {
						a_snapshot.layerBase[end] = a_tables.layerBase[end];
						a_snapshot.layerOf[end] = a_tables.layerOf[end];
					}
				a_snapshot.changeLog = a_tables.changeLog;
				a_snapshot.publicationLog = a_tables.publicationLog;
			}
			if (a_plan.materials)
				a_snapshot.materialLog = a_tables.materialLog;
			if (a_plan.extras) {
				a_snapshot.extraRows.resize(a_tables.extraRows.size(), 0.0f);
				for (const std::uint32_t offset : a_tables.extrasBlockLog.From(a_snapshot.extrasBlockLog.End()))
					if ((std::size_t(offset) + kExtraRows) * 4 <= a_tables.extraRows.size())
						std::copy_n(a_tables.extraRows.begin() + std::ptrdiff_t(offset) * 4, std::size_t(kExtraRows) * 4, a_snapshot.extraRows.begin() + std::ptrdiff_t(offset) * 4);
				a_snapshot.extrasBlockLog = a_tables.extrasBlockLog;
			}
		}

		// On the lane, since an import lease the snapshot drops must never be let go on a pool worker.
		void ReplayGeometry(SceneTables& a_snapshot, const SceneTables& a_tables, bool a_replay)
		{
			if (a_replay) {
				const std::size_t geometrySlots = a_tables.geometries.size();
				a_snapshot.GeometryColumns([geometrySlots](auto& a_column, auto&&... a_initial) { a_column.resize(geometrySlots, a_initial...); });
				for (const std::uint32_t slot : SlotsNamed(a_tables.geometryLog, a_snapshot.geometryLog.End(), geometrySlots))
					ForGeometryColumns(a_snapshot, a_tables, [slot](auto& a_to, const auto& a_from) { a_to[slot] = a_from[slot]; });
			} else {
				ForGeometryColumns(a_snapshot, a_tables, [](auto& a_to, const auto& a_from) { a_to = a_from; });
			}
			a_snapshot.geometryLog = a_tables.geometryLog;
		}
	}

	void CoordinatorPublication::TablesTraits::CatchUp(SceneTables& a_snapshot, const SceneTables& a_source, Spare&)
	{
		DCLF_ZONE("CS.DCLF.Scene.PublishTables.Spare");
		ReplayTables(a_snapshot, a_source, PlanTablesReplay(a_snapshot, a_source), false);
	}

	/**
	 * @brief Brings the geometry columns of the free snapshots up to the published one. They hold import leases, so a snapshot that is not
	 * taken would keep the places meshes moved out of, and with them whole pages.
	 */
	void Coordinator::RefreshIdleTables()
	{
		if (!publishedTables)
			return;
		for (auto& entry : *tablesPool) {
			if (!TablesPool::Free(entry) || TablesPool::Busy(entry) || entry.snapshot->geometryLog.End() == publishedTables->geometryLog.End())
				continue;
			DCLF_ZONE("CS.DCLF.Scene.RefreshIdleTables");
			std::atomic_thread_fence(std::memory_order_acquire);  // pairs with the last holder's release, since use_count reads relaxed
			ReplayGeometry(*entry.snapshot, *publishedTables, PlanTablesReplay(*entry.snapshot, *publishedTables).geometry);
		}
	}

	void Coordinator::ReleaseWorldTables()
	{
		publishedTables.reset();
		publishedLookups.reset();
		publishedLookupsKey = {};
		// Texture streaming reads it, which would keep the world's leases and textures wanted.
		LatestScene().Publish(nullptr);
		tablesPool.emplace();
		retiredImports.clear();
	}

	void Coordinator::PublishTables()
	{
		DCLF_ZONE("CS.DCLF.Scene.PublishTables");
		// Higher the less there is to replay, and 0 for a snapshot the logs no longer reach.
		const auto reach = [this](const TablesPool::Entry& a_entry) -> std::uint64_t {
			const std::uint64_t change = a_entry.snapshot->changeLog.End(), material = a_entry.snapshot->materialLog.End();
			return tables.changeLog.Readable(change) && tables.materialLog.Readable(material) ? change + material + 1 : 0;
		};
		TablesPool::Taken taken;
		{
			DCLF_ZONE("CS.DCLF.Scene.PublishTables.Pool");
			RetireIntoChain();
			// The catch-up writes the logs the ranking reads, and its source is an older publication to take again.
			for (auto& entry : *tablesPool) {
				TablesPool::FinishSpare(entry);
				entry.source.reset();
			}
			// The one taken here, the next spare and two more. Leases of the rest go here, on the lane.
			constexpr std::size_t kFreeTables = 4;
			tablesPool->Trim(kFreeTables, reach);
			taken = tablesPool->Take(reach);
		}
		const std::shared_ptr<SceneTables> target = (*tablesPool)[taken.index].snapshot;
		SceneTables& snapshot = *target;

		// Replays what the logs name since the snapshot's own end, keeps families whose stamps stood and copies the rest whole.
		const TablesReplayPlan plan = taken.grew ? TablesReplayPlan{} : PlanTablesReplay(snapshot, tables);
		static_cast<SceneTablesWhole&>(snapshot) = tables;
		ReplayTables(snapshot, tables, plan, true);
		if (!plan.objects) {
			ForLoggedColumns(snapshot, tables, [](auto& a_to, auto& a_from, std::uint32_t) { a_to = a_from; });
			ForSidedColumns(snapshot, tables, [](auto& a_to, auto& a_from, auto) { a_to = a_from; });
			snapshot.changeLog = tables.changeLog;
			snapshot.publicationLog = tables.publicationLog;
		}
		if (!plan.materials) {
			snapshot.materials = tables.materials;
			snapshot.materialVersion = tables.materialVersion;
			snapshot.materialTenancy = tables.materialTenancy;
			snapshot.materialLog = tables.materialLog;
		}
		if (!plan.extras) {
			snapshot.extraRows = tables.extraRows;
			snapshot.extrasBlockLog = tables.extrasBlockLog;
		}
		DCLF_ZONE_NAMED(familiesZone, "CS.DCLF.Scene.PublishTables.Families", true);
		{
			DCLF_ZONE("CS.DCLF.Scene.PublishTables.TableFamilies");
			snapshot.families.Publish(tables.families, !taken.grew);
			tables.families.ClosePublished();
		}
		if (!plan.samePipelines) {
			DCLF_ZONE("CS.DCLF.Scene.PublishTables.PipelineFamily");
			snapshot.pipelines = tables.pipelines;
			snapshot.pipelineBindingVersion = tables.pipelineBindingVersion;
			snapshot.pipelineTechniquePass = tables.pipelineTechniquePass;
			snapshot.permutations = tables.permutations;
		}
		{
			DCLF_ZONE("CS.DCLF.Scene.PublishTables.Geometry");
			ReplayGeometry(snapshot, tables, plan.geometry);
		}

		tables.publicationLog.Trim(1u << 16);
		{
			DCLF_ZONE("CS.DCLF.Scene.PublishTables.Retirement");
			// The publication made of these tables takes the next number.
			snapshot.holds = ::Snapshot::VersionHolds::Get().Begin(publicationSequence + 1);
			publishedRetirement = std::make_shared<const RetirementNode>(retirement.Publish(), snapshot.holds);
			snapshot.publishedSequence = publicationSequence + 1;
		}
		publishedTables = target;
		{
			// The preparation pool catches up the free snapshot nearest the logs, so the next publication replays only its own changes into it.
			DCLF_ZONE("CS.DCLF.Scene.PublishTables.SpareDispatch");
			tablesPool->DispatchSpare(
				taken.index, publishedTables, false,
				[&](const TablesPool::Entry& a_entry) {
					const std::uint64_t reached = reach(a_entry);
					return reached ? std::optional(reached) : std::nullopt;
				},
				[](TablesPool::Entry&, TablesPool::Spare&) {},
				[](std::function<void()> a_job) {
					return ::RenderGraph::Frame::SharedExecutor().Dispatch(::RenderGraph::Frame::DetachedScope(), ::RenderGraph::Frame::Executor::Preparation,
						org::async::TaskDispatch::Cpu, "DCLF tables spare", [job = std::move(a_job)](const auto&) { job(); });
				});
		}
	}
}

namespace SceneRenderer
{
	PublishedScene LatestPublishedScene()
	{
		const auto latest = Scene::LatestScene().Read();
		return latest ? *latest : PublishedScene{};
	}
}
