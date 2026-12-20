// The entries DCLF has whole: their plans, their admission, and the roots it owns for them.
#include "SceneRenderer/Handoff/EntryOwnership.h"

#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/EngineAccess/HookSites.h"
#include "SceneRenderer/EngineAccess/LiveReads.h"
#include "SceneRenderer/EngineAccess/ShellState.h"
#include "SceneRenderer/Extensions/CullInputs.h"
#include "SceneRenderer/Extensions/EngineEvents.h"
#include "SceneRenderer/Extensions/RootStates.h"
#include "SceneRenderer/Render/IndirectDraws.h"
#include "SceneRenderer/Scene/Coordinator/Coordinator.h"
#include "Snapshot/Holders.h"
#include "SceneRenderer/Scene/EntrySpace.h"
#include "SceneRenderer/Scene/FrameView/FrameView.h"
#include "Utils/Zones.h"

#include <algorithm>
#include <cstring>

namespace SceneRenderer
{
	EntryOwnership& EntryOwnership::Get()
	{
		static EntryOwnership instance;
		return instance;
	}

	std::int32_t EntryOwnership::SwitchIndex(const RE::NiSwitchNode* a_switch)
	{
		return Engine::ReadSwitch(*a_switch).index;
	}

	bool EntryOwnership::MemberShown(std::uint32_t a_m, const RE::NiAVObject* a_root) const
	{
		if (!cut.memberLive[a_m])
			return false;
		for (const RE::NiAVObject* object = cut.members[a_m].geometry; object; object = object == a_root ? nullptr : object->parent)
			if (object->GetFlags().any(RE::NiAVObject::Flag::kHidden))
				return false;
		return true;
	}

	bool EntryOwnership::MemberDrawable(std::int32_t a_object)
	{
		return (Scene::FrameView::Get().SetPhasesOf(a_object) & kSetMain) != 0;
	}

	void EntryOwnership::RefreshLive(std::uint32_t a_e)
	{
		for (std::uint32_t m = cut.memberBegin[a_e]; m < cut.memberEnd[a_e]; ++m)
			cut.memberLive[m] = PathSelected(cut.members[m]) ? 1 : 0;
	}

	namespace
	{
		/** @brief A record's class name. RTTI objects are static data in their module, so reading one is not a read of the scene. */
		const char* RttiName(const SceneCapture::NodeRecord& a_record)
		{
			const auto* rtti = static_cast<const RE::NiRTTI*>(a_record.rtti);  // lifetime-ok: static data
			return rtti && rtti->name ? rtti->name : "no RTTI";
		}

		// PlanFromMirror's reason for a subtree the mirror does not hold whole.
		constexpr const char* kUnrecorded = "a node without a mirror record";

		bool RecordIs(const SceneCapture::NodeRecord& a_record, const char* a_name)
		{
			return std::strcmp(RttiName(a_record), a_name) == 0;
		}
	}

	std::shared_ptr<const EntryCutPlan> EntryOwnership::PlanFromMirror(const SceneMirror& a_mirror, const RE::NiAVObject* a_root,
		const std::function<std::pair<std::int32_t, std::uint8_t>(const RE::BSGeometry*)>& a_geometry) const
	{
		if (!installed || !a_root)
			return nullptr;
		// Judge each node and geometry by its OnVisible slot, not its RTTI. A hidden static is left out. A node the mirror has no record
		// of rejects the entry until a structural event writes it again.
		auto plan = std::make_shared<EntryCutPlan>();
		auto& out = *plan;
		std::vector<std::pair<const RE::NiSwitchNode*, std::int32_t>> path;
		const char* rejected = nullptr;
		std::uint32_t ours = 0, others = 0, hidden = 0;
		const auto visit = [&](const auto& a_self, const void* a_key, bool a_isRoot) -> void {
			if (rejected || !a_key)
				return;
			const auto* record = a_mirror.Node(a_key);
			if (!record) {
				rejected = kUnrecorded;
				return;
			}
			const std::uintptr_t onVisible = record->onVisible;
			if (record->kind & SceneCapture::kKindGeometry) {
				const bool appends = onVisible == geometryOnVisible || onVisible == wideOnVisible.dynamic || onVisible == wideOnVisible.subIndex ||
				                     onVisible == wideOnVisible.segmented;
				if (!appends) {
					rejected = RttiName(*record);
					return;
				}
				const auto* geometry = static_cast<const RE::BSGeometry*>(a_key);  // lifetime-ok: a key, not followed
				const auto [object, verdict] = a_geometry(geometry);
				// A hidden static's geometry is neither. Unhiding it replans the entry.
				if (verdict == Eligibility::kEntryHiddenStatic) {
					++hidden;
					return;
				}
				const bool mine = verdict == Eligibility::kEntryMember;
				const auto begin = static_cast<std::uint32_t>(out.switchPaths.size());
				out.switchPaths.insert(out.switchPaths.end(), path.begin(), path.end());
				out.members.push_back({ geometry, mine, mine ? object : -1, begin, static_cast<std::uint32_t>(out.switchPaths.size()) });
				++(mine ? ours : others);
				return;
			}
			const bool node = (record->kind & SceneCapture::kKindNode) != 0;
			if (node && !a_isRoot && onVisible == wideOnVisible.switchNode) {
				const auto* switchNode = static_cast<const RE::NiSwitchNode*>(a_key);  // lifetime-ok: a key, not followed
				out.switches.push_back(switchNode);
				for (std::size_t c = 0; c < record->children.size(); ++c) {
					path.emplace_back(switchNode, static_cast<std::int32_t>(c));
					a_self(a_self, record->children[c], false);
					path.pop_back();
				}
				return;
			}
			const bool fadeRoot = a_isRoot && (RecordIs(*record, "BSFadeNode") || RecordIs(*record, "BSLeafAnimNode") || RecordIs(*record, "BSTreeNode"));
			const bool plain = onVisible == wideOnVisible.node || onVisible == wideOnVisible.engineNode || onVisible == wideOnVisible.multiBound ||
			                   onVisible == wideOnVisible.billboard || onVisible == wideOnVisible.ordered;
			if (!node || !(plain || fadeRoot)) {
				rejected = RttiName(*record);
				return;
			}
			for (const void* child : record->children)
				a_self(a_self, child, false);
		};
		visit(visit, a_root, true);
		// Nothing of DCLF's leaves nothing to own, except under a root that holds only hidden statics, which nobody draws until unhidden.
		const bool empty = !ours && !(hidden && !others);
		out.rejectReason = rejected ? rejected : empty ? "no DCLF geometry" :
		                                                 nullptr;
		if (rejected || empty) {
			out.members.clear();
			out.switchPaths.clear();
			out.switches.clear();
			out.plan = static_cast<std::uint8_t>(EntryPlan::Rejected);
			return plan;
		}
		const auto* root = a_mirror.Node(a_root);
		const auto kind = RecordIs(*root, "BSFadeNode")     ? EntryPlan::FadeRoot :
		                  RecordIs(*root, "BSLeafAnimNode") ? EntryPlan::LeafRoot :
		                  RecordIs(*root, "BSTreeNode")     ? EntryPlan::TreeRoot :
		                                                      EntryPlan::Plain;
		out.plan = static_cast<std::uint8_t>(kind);
		return plan;
	}

	void EntryOwnership::Update()
	{
		DCLF_ZONE("CS.DCLF.EntryOwnership");
		++counters.frames;
		// A frame without candidates drops the switch changes, so the next one reads every switch.
		const bool switchResync = Scene::FrameView::Get().TakeSwitchChanges(switchChanges);
		liveStale = switchResync || liveStale;
		const auto candidates = Scene::FrameView::Get().GetEntryCandidates();
		if (!candidates) {
			liveStale = true;
			return;
		}
		const std::int64_t start = Engine::Now();
		// Entries whose versions moved since the last snapshot are planned again. The rest stand.
		if (cut.candidates != candidates) {
			std::vector<std::uint32_t> changedEntries;
			ChangedEntriesByLog(cut.candidates.get(), *candidates, changedEntries);
			SyncCut(candidates, changedEntries);
		}
		// Switch events name the entries to read again. A resync or skipped frame reads all.
		if (liveStale) {
			std::fill(cut.memberLive.begin(), cut.memberLive.end(), std::uint8_t(1));
			for (std::uint32_t e = 0; e < cut.switchBegin.size(); ++e)
				if (cut.switchBegin[e] != cut.switchEnd[e])
					RefreshLive(e);
			++counters.switchesReadWhole;
		} else {
			for (const auto* node : switchChanges)
				if (const auto it = cut.switchEntry.find(node); it != cut.switchEntry.end()) {
					RefreshLive(it->second);
					++counters.switchEntriesRead;
				}
		}
		liveStale = false;
		RunAdmission();
		if (!ownDirty.empty())
			SyncRootOwnership();
		++counters.updatedFrames;
		counters.ticks += Engine::Now() - start;
		if (countersWanted.exchange(false, std::memory_order_acq_rel))
			EndWindow();
	}

	void EntryOwnership::NoteJoined(const std::vector<const RE::BSGeometry*>& a_joined)
	{
		if (!cut.candidates)
			return;
		// By pointer alone. Nothing here is dereferenced.
		const auto& candidates = *cut.candidates;
		for (const auto* geometry : a_joined)
			if (const auto it = candidates.geometries.find(geometry); it != candidates.geometries.end() && it->second < candidates.geometryEntry.size())
				cut.pendingAdmission.push_back(candidates.geometryEntry[it->second]);
	}

	void EntryOwnership::SyncCut(const std::shared_ptr<const EntrySpace>& a_candidates, std::span<const std::uint32_t> a_changed)
	{
		cut.candidates = a_candidates;
		const auto& candidates = *a_candidates;
		const std::uint32_t capacity = candidates.Capacity();
		const auto resize = [this](std::size_t a_size) {
			cut.roots.resize(a_size, nullptr);
			cut.plans.resize(a_size, EntryPlan::Rejected);
			cut.memberBegin.resize(a_size, 0u);
			cut.memberEnd.resize(a_size, 0u);
			cut.switchBegin.resize(a_size, 0u);
			cut.switchEnd.resize(a_size, 0u);
			cut.admitted.resize(a_size, std::uint8_t(0));
			cut.rejectReason.resize(a_size, nullptr);
		};
		resize(std::max<std::size_t>(capacity, cut.roots.size()));
		for (const std::uint32_t e : a_changed) {
			if (const auto* old = cut.roots[e]) {
				for (std::uint32_t w = cut.switchBegin[e]; w < cut.switchEnd[e]; ++w)
					if (const auto it = cut.switchEntry.find(cut.switches[w]); it != cut.switchEntry.end() && it->second == e)
						cut.switchEntry.erase(it);
				if (e >= capacity || candidates.entryNodes[e] != old)
					cut.admittedRoots.erase(old);
			}
			cut.garbage += cut.memberEnd[e] - cut.memberBegin[e];
			cut.memberBegin[e] = cut.memberEnd[e] = static_cast<std::uint32_t>(cut.members.size());
			cut.switchBegin[e] = cut.switchEnd[e] = static_cast<std::uint32_t>(cut.switches.size());
			cut.plans[e] = EntryPlan::Rejected;
			cut.admitted[e] = 0;
			cut.rejectReason[e] = nullptr;
			ownDirty.push_back(e);
			const auto* root = e < capacity ? candidates.entryNodes[e] : nullptr;
			cut.roots[e] = root;
			if (!root)
				continue;
			// The coordinator planned the entry from its mirror as it wrote it (PlanFromMirror).
			static const EntryCutPlan unplanned{ .plan = static_cast<std::uint8_t>(EntryPlan::Rejected), .rejectReason = "no plan" };
			const auto* plan = e < candidates.entryPlans.size() ? candidates.entryPlans[e].get() : nullptr;
			SplicePlan(e, plan ? *plan : unplanned);
			++counters.plans;
			counters.plansUnrecorded += plan && plan->rejectReason == kUnrecorded ? 1 : 0;
		}
		resize(capacity);
		std::erase_if(cut.pendingAdmission, [capacity](std::uint32_t a_e) { return a_e >= capacity; });
		// Repack once garbage exceeds live members, so it costs one copy per member let go.
		if (cut.garbage > cut.members.size() / 2)
			CompactCut();
	}

	void EntryOwnership::SplicePlan(std::uint32_t a_e, const EntryCutPlan& a_plan)
	{
		const std::uint32_t e = a_e;
		const auto* root = cut.roots[e];
		cut.plans[e] = static_cast<EntryPlan>(a_plan.plan);
		cut.rejectReason[e] = a_plan.rejectReason;
		if (cut.plans[e] == EntryPlan::Rejected)
			return;
		const auto pathBase = static_cast<std::uint32_t>(cut.switchPaths.size());
		cut.switchPaths.insert(cut.switchPaths.end(), a_plan.switchPaths.begin(), a_plan.switchPaths.end());
		for (const auto& member : a_plan.members)
			cut.members.push_back({ member.geometry, member.ours, member.object, member.switchBegin + pathBase, member.switchEnd + pathBase });
		cut.switches.insert(cut.switches.end(), a_plan.switches.begin(), a_plan.switches.end());
		cut.memberEnd[e] = static_cast<std::uint32_t>(cut.members.size());
		cut.switchEnd[e] = static_cast<std::uint32_t>(cut.switches.size());
		cut.memberLive.resize(cut.members.size(), 1);
		for (std::uint32_t w = cut.switchBegin[e]; w < cut.switchEnd[e]; ++w)
			cut.switchEntry.insert_or_assign(cut.switches[w], e);
		RefreshLive(e);
		// Admitted again if its DCLF members are unchanged, otherwise queued for RunAdmission.
		if (const auto it = cut.admittedRoots.find(root); it != cut.admittedRoots.end() && it->second == MemberSignature(e))
			cut.admitted[e] = 1;
		else
			cut.pendingAdmission.push_back(e);
	}

	void EntryOwnership::CompactCut()
	{
		std::vector<Cut::Member> members;
		std::vector<std::pair<const RE::NiSwitchNode*, std::int32_t>> switchPaths;
		std::vector<const RE::NiSwitchNode*> switches;
		std::vector<std::uint8_t> memberLive;
		for (std::uint32_t e = 0; e < cut.roots.size(); ++e) {
			const auto begin = static_cast<std::uint32_t>(members.size());
			for (std::uint32_t m = cut.memberBegin[e]; m < cut.memberEnd[e]; ++m) {
				auto member = cut.members[m];
				const auto pathBegin = static_cast<std::uint32_t>(switchPaths.size());
				switchPaths.insert(switchPaths.end(), cut.switchPaths.begin() + member.switchBegin, cut.switchPaths.begin() + member.switchEnd);
				member.switchBegin = pathBegin;
				member.switchEnd = static_cast<std::uint32_t>(switchPaths.size());
				members.push_back(member);
				memberLive.push_back(cut.memberLive[m]);
			}
			cut.memberBegin[e] = begin;
			cut.memberEnd[e] = static_cast<std::uint32_t>(members.size());
			const auto switchBegin = static_cast<std::uint32_t>(switches.size());
			switches.insert(switches.end(), cut.switches.begin() + cut.switchBegin[e], cut.switches.begin() + cut.switchEnd[e]);
			cut.switchBegin[e] = switchBegin;
			cut.switchEnd[e] = static_cast<std::uint32_t>(switches.size());
		}
		cut.members = std::move(members);
		cut.switchPaths = std::move(switchPaths);
		cut.switches = std::move(switches);
		cut.memberLive = std::move(memberLive);
		cut.garbage = 0;
		++counters.compactions;
	}

	void EntryOwnership::RunAdmission()
	{
		const auto& candidates = *cut.candidates;
		std::vector<std::uint32_t> retry;
		for (const std::uint32_t e : cut.pendingAdmission) {
			if (e >= cut.admitted.size() || cut.admitted[e] || cut.plans[e] == EntryPlan::Rejected)
				continue;
			bool all = true;
			for (std::uint32_t m = cut.memberBegin[e]; m < cut.memberEnd[e] && all; ++m) {
				const auto& member = cut.members[m];
				// A member the snapshot does not list may be gone, so wait for a snapshot that lists it.
				if (!candidates.geometries.contains(member.geometry)) {
					all = false;
					retry.push_back(e);
					break;
				}
				all = !member.ours || !MemberShown(m, cut.roots[e]) || MemberDrawable(member.object);
			}
			if (all) {
				cut.admitted[e] = 1;
				cut.admittedRoots.insert_or_assign(cut.roots[e], MemberSignature(e));
				ownDirty.push_back(e);
				++counters.admitted;
			}
		}
		cut.pendingAdmission = std::move(retry);
	}

	std::uint64_t EntryOwnership::MemberSignature(std::uint32_t a_e) const
	{
		std::uint64_t signature = 0;
		for (std::uint32_t m = cut.memberBegin[a_e]; m < cut.memberEnd[a_e]; ++m)
			if (cut.members[m].ours)
				signature += ankerl::unordered_dense::hash<const RE::BSGeometry*>{}(cut.members[m].geometry);
		return signature;
	}

	std::uint8_t EntryOwnership::OwnStateOf(std::uint32_t a_e) const
	{
		if (a_e >= cut.plans.size() || !cut.roots[a_e] || !cut.admitted[a_e] || cut.plans[a_e] == EntryPlan::Rejected)
			return kOwnNone;
		return cut.plans[a_e] == EntryPlan::Plain ? kOwnPlain : kOwnFade;
	}

	void EntryOwnership::SyncRootOwnership()
	{
		// An admitted fade root's fade is FadeStateCS's from the next frame. Its kAccumulated is written at AtUpdateEntry: a clear bit
		// would stop FUN_1402cff60 animating a root that never fades.
		// Only the entries in ownDirty are judged. Those that moved leave their old state's sets before joining the new one.
		std::sort(ownDirty.begin(), ownDirty.end());
		ownDirty.erase(std::unique(ownDirty.begin(), ownDirty.end()), ownDirty.end());
		std::vector<std::uint32_t> joined;
		std::vector<const RE::NiAVObject*> fadeLeft, fadeJoined;
		for (const std::uint32_t e : std::exchange(ownDirty, {})) {
			if (ownState.size() <= e) {
				ownState.resize(e + 1, kOwnNone);
				ownRoot.resize(e + 1, nullptr);
			}
			const std::uint8_t state = OwnStateOf(e);
			const auto* root = state != kOwnNone ? cut.roots[e] : nullptr;
			if (state == ownState[e] && root == ownRoot[e])
				continue;
			if (const auto* old = ownRoot[e]) {
				ownedRoots.erase(old);
				if (ownState[e] == kOwnFade) {
					fadeLeft.push_back(old);
					if (const auto it = ownedFadeRootPosition.find(old); it != ownedFadeRootPosition.end()) {
						const std::uint32_t at = it->second;
						ownedFadeRootPosition.erase(it);
						if (at + 1 != ownedFadeRoots.size()) {
							ownedFadeRoots[at] = ownedFadeRoots.back();
							ownedFadeRootPosition.insert_or_assign(ownedFadeRoots[at], at);
						}
						ownedFadeRoots.pop_back();
					}
				}
			}
			ownState[e] = state;
			ownRoot[e] = root;
			if (root)
				joined.push_back(e);
		}
		for (const std::uint32_t e : joined) {
			const auto* root = ownRoot[e];
			ownedRoots.insert(root);
			if (ownState[e] != kOwnFade)
				continue;
			if (ownedFadeRootPosition.try_emplace(root, static_cast<std::uint32_t>(ownedFadeRoots.size())).second)
				ownedFadeRoots.push_back(root);
			fadeJoined.push_back(root);
		}
		if (fadeLeft.empty() && fadeJoined.empty())
			return;
		// The coordinator takes the owned set whole, latest wins.
		Scene::FrameView::Get().PostOwnedRoots(ownedFadeRoots);
		Extensions::OwnedRootsChanged({ fadeLeft, fadeJoined });
	}

	namespace
	{
		[[maybe_unused]] const bool g_entryOwnershipHolders = ::Snapshot::Holders::Register({ .name = "DCLF.EntryOwnership.OwnedRoots",
			.bound = ::Snapshot::Holders::Bound::World, .side = ::Snapshot::Holders::Side::Game,
			.count = [] { return ::Snapshot::Holders::Count{ .items = EntryOwnership::Get().OwnedRootCount() }; },
			.holds = "a root DCLF owns, reported to the owned-roots observers (raw key: the observers hold what they keep for it)",
			.end = &EntryOwnership::EndWorld, .order = ::Snapshot::Holders::EndOrder::EntryOwnership });
	}

	void EntryOwnership::LeaveWorld()
	{
		if (!installed)
			return;
		std::vector<const RE::NiAVObject*> fadeLeft;
		fadeLeft.reserve(ownedFadeRoots.size());
		for (const void* root : ownedFadeRoots)
			fadeLeft.push_back(static_cast<const RE::NiAVObject*>(root));  // lifetime-ok: a key the observers match, never read
		cut = {};
		ownState.clear();
		ownRoot.clear();
		ownDirty.clear();
		ownedRoots.clear();
		ownedFadeRoots.clear();
		ownedFadeRootPosition.clear();
		liveStale = true;
		Scene::FrameView::Get().PostOwnedRoots(ownedFadeRoots);
		if (!fadeLeft.empty())
			Extensions::OwnedRootsChanged({ fadeLeft, {} });
	}

	void EntryOwnership::AtUpdateEntry()
	{
		if (!installed)
			return;
		DCLF_ZONE("CS.DCLF.AccumulatedWrites");
		IndirectDraws::Get().WriteAccumulated([this](const void* a_root) { return ownedRoots.contains(a_root); });
		// The tree manager's loop later in this Main::Update reads these writes. Features/Fades' fade writers run last.
		Extensions::OwnedRootsUpdateEntry();
		// The observers' late point, after the writes.
		Extensions::OwnedRootsAfterWrites();
	}

	void EntryOwnership::EndWindow()
	{
		auto& window = counters;
		for (std::uint32_t e = 0; e < cut.plans.size(); ++e) {
			const auto* root = cut.roots[e];
			if (!root)
				continue;
			++window.entries;
			if (cut.plans[e] != EntryPlan::Rejected) {
				++(cut.admitted[e] ? window.owned : window.waiting);
				continue;
			}
			const char* reason = cut.rejectReason[e] ? cut.rejectReason[e] : "?";
			auto it = std::ranges::find(window.rejected, std::string_view(reason), [](const auto& a_entry) { return std::string_view(a_entry.reason); });
			if (it == window.rejected.end())
				it = window.rejected.insert(window.rejected.end(), { reason, 0, root->name.c_str() ? root->name.c_str() : "" });
			++it->entries;
		}
		std::ranges::sort(window.rejected, std::ranges::greater{}, &Counters::Rejection::entries);
		std::atomic_store(&countersTaken, std::shared_ptr<const Counters>(std::make_shared<Counters>(std::exchange(counters, {}))));
	}

	std::shared_ptr<const EntryOwnership::Counters> EntryOwnership::TakeCounters()
	{
		countersWanted.store(true, std::memory_order_release);
		return std::atomic_exchange(&countersTaken, std::shared_ptr<const Counters>{});
	}

	void EntryOwnership::Install()
	{
		if (installed)
			return;
		const auto base = REL::Module::get().base();
		// Without the main walk and the root states nothing builds the programs or the fades the owned roots need.
		// One missing means a failed install, and PostPostLoad fails at its end.
		if (!Extensions::MainWalkInstalled() || !Extensions::RootStatesInstalled()) {
			HookSites::NoteFailed("the entry ownership", !Extensions::MainWalkInstalled() ? "the main walk's hook (Features/Portals) is not installed" :
																							"the root states' hooks (Features/Fades) are not installed");
			return;
		}
		Extensions::NoteEntryOwnershipInstalled();
		REL::Relocation<std::uintptr_t> triShape{ RE::VTABLE_BSTriShape[0] };
		geometryOnVisible = reinterpret_cast<const std::uintptr_t*>(triShape.address())[0x34];
		// A slot may hold another hook that ends in the engine's function, so both the slot and the engine's NiNode::OnVisible count.
		// The startup log names each slot's module.
		const auto slot = [](std::uintptr_t a_vtable) { return reinterpret_cast<const std::uintptr_t*>(a_vtable)[0x34]; };
		wideOnVisible.node = slot(REL::Relocation<std::uintptr_t>{ RE::VTABLE_NiNode[0] }.address());
		wideOnVisible.engineNode = base + Engine::Offset{ { 70307 }, { 68956 } };
		wideOnVisible.multiBound = slot(REL::Relocation<std::uintptr_t>{ RE::VTABLE_BSMultiBoundNode[0] }.address());
		wideOnVisible.switchNode = slot(REL::Relocation<std::uintptr_t>{ RE::VTABLE_NiSwitchNode[0] }.address());
		wideOnVisible.billboard = slot(REL::Relocation<std::uintptr_t>{ RE::VTABLE_NiBillboardNode[0] }.address());
		wideOnVisible.ordered = slot(REL::Relocation<std::uintptr_t>{ RE::VTABLE_BSOrderedNode[0] }.address());
		wideOnVisible.dynamic = slot(REL::Relocation<std::uintptr_t>{ RE::VTABLE_BSDynamicTriShape[0] }.address());
		wideOnVisible.subIndex = slot(REL::Relocation<std::uintptr_t>{ RE::VTABLE_BSSubIndexTriShape[0] }.address());
		wideOnVisible.segmented = slot(REL::Relocation<std::uintptr_t>{ RE::VTABLE_BSSegmentedTriShape[0] }.address());
		const auto where = [base](std::uintptr_t a_function) {
			HMODULE module = nullptr;
			char path[MAX_PATH]{};
			if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCSTR>(a_function), &module) &&
				module && GetModuleFileNameA(module, path, MAX_PATH)) {
				const std::string_view name(path);
				const auto cut = name.find_last_of("\\/");
				return fmt::format("{:#x} ({})", a_function - (reinterpret_cast<std::uintptr_t>(module) == base ? base : reinterpret_cast<std::uintptr_t>(module)),
					cut == std::string_view::npos ? name : name.substr(cut + 1));
			}
			return fmt::format("{:#x}", a_function);
		};
		logger::info(
			"[DCLF] entry ownership: OnVisible slots: NiNode {}, BSMultiBoundNode {}, NiSwitchNode {}, NiBillboardNode {}, BSOrderedNode {}, BSGeometry {}, "
			"BSDynamicTriShape {}, BSSubIndexTriShape {}, BSSegmentedTriShape {}",
			where(wideOnVisible.node), where(wideOnVisible.multiBound), where(wideOnVisible.switchNode), where(wideOnVisible.billboard), where(wideOnVisible.ordered),
			where(geometryOnVisible), where(wideOnVisible.dynamic), where(wideOnVisible.subIndex), where(wideOnVisible.segmented));
		installed = true;
	}
}
