// The coordinator's scene pump. Scene passes run on the scene lane, one at a time, whenever a producer wakes the pump.
// The frame never kicks or joins them. Also decides whether a pass publishes and when.

#include "Internal.h"
#include "Utils/Zones.h"
#include "SceneRenderer/Scene/FrameView/FrameView.h"

#include "SceneRenderer/EngineAccess/RenderThreadBudget.h"
#include "SceneRenderer/Render/IndirectDraws.h"
#include "SceneRenderer/Runtime/SceneScheduler.h"
#include "SceneRenderer/Scene/SceneWake.h"
#include "Snapshot/Holders.h"
#include "SceneRenderer/Shading/FrameGlobals.h"
#include "SceneRenderer/Observe/ReportEvents.h"
#include "SceneRenderer/Observe/ReportSchedule.h"
#include "RenderGraph/Async/Lanes.h"
#include "RenderGraph/Fatal.h"

#include <ORGModuleServices/Async/SerializedTaskPump.h>

#include <algorithm>
#include <format>
#include <ranges>
#include <sstream>
#include <type_traits>

namespace SceneRenderer
{
	namespace
	{
		// Never destroyed, since a wake may come while the process tears down.
		std::atomic<org::async::SerializedTaskPump*> scenePump{ nullptr };
		// A producer whose bit is already set leaves the Notify to the one that set it. Any set bit means a pass is queued.
		std::atomic<std::uint32_t> scenePassReasons{ 0 };
		std::atomic<bool> scenePassesLoading{ false };
		// One cache line per source, since the job threads count them.
		struct alignas(64) DeferredCount
		{
			std::atomic<std::uint64_t> count{ 0 };
			std::byte padding[64 - sizeof(std::atomic<std::uint64_t>)]{};  // a line each, explicit (C4324)
		};
		std::array<DeferredCount, static_cast<std::size_t>(SceneWake::Count)> scenePassDeferred{};
		// The pass running now, for a stall report: its thread (0 between passes) and GetTickCount64 at its start. The last pass's end too.
		std::atomic<std::uint32_t> passThread{ 0 };
		std::atomic<std::uint64_t> passStartTick{ 0 };
		std::atomic<std::uint64_t> passEndTick{ 0 };
		thread_local std::uint32_t wakeBatchDepth = 0;
		thread_local std::uint32_t wakeBatched = 0;

		/** @brief Notifies the pump only when no pass was queued yet. */
		void WakeScenePassBits(std::uint32_t a_bits)
		{
			auto* pump = scenePump.load(std::memory_order_acquire);
			if (!pump || !a_bits)
				return;
			// Pairs with the fence ScenePass makes after taking the reasons. Either that pass's drains see the push, or this read sees the
			// reasons taken and this wake queues the next pass.
			std::atomic_thread_fence(std::memory_order_seq_cst);
			if ((scenePassReasons.load(std::memory_order_relaxed) & a_bits) == a_bits)
				return;
			if (scenePassReasons.fetch_or(a_bits, std::memory_order_acq_rel) != 0)
				return;
			(void)pump->Notify();
		}

		const std::shared_ptr<const FrameGlobals>& NoFrameGlobals()
		{
			static const auto none = std::make_shared<const FrameGlobals>();
			return none;
		}
	}

	void WakeScenePass(SceneWake a_source)
	{
		static_assert(static_cast<std::uint32_t>(SceneWake::Count) <= 32, "a bit per source");
		// A load pushes thousands of events a frame, so during a load they drain once a Present instead.
		const bool engineEvent = a_source >= SceneWake::Attach && a_source <= SceneWake::SwitchEvent;
		if (engineEvent && scenePassesLoading.load(std::memory_order_relaxed))
			return;
		// Inside the frame's render the engine sets and undoes these for its own views, so the frame's next pass takes them.
		// An attach, a detach or a switch still wakes.
		const bool renderToggle = a_source == SceneWake::Hidden || a_source == SceneWake::Leaf || a_source == SceneWake::PropertyUpdate ||
		                          a_source == SceneWake::AlphaUpdate || a_source == SceneWake::PropertyEvent;
		if (renderToggle && Snapshot::CopyGroup::Active()) {
			scenePassDeferred[static_cast<std::size_t>(a_source)].count.fetch_add(1, std::memory_order_relaxed);
			return;
		}
		const std::uint32_t bit = 1u << static_cast<std::uint32_t>(a_source);
		if (wakeBatchDepth) {
			wakeBatched |= bit;
			return;
		}
		WakeScenePassBits(bit);
	}

	void SetScenePassLoading(bool a_loading)
	{
		scenePassesLoading.store(a_loading, std::memory_order_relaxed);
	}

	std::array<std::uint64_t, static_cast<std::size_t>(SceneWake::Count)> TakeScenePassDeferred()
	{
		std::array<std::uint64_t, static_cast<std::size_t>(SceneWake::Count)> taken{};
		for (std::size_t s = 0; s < taken.size(); ++s)
			taken[s] = scenePassDeferred[s].count.exchange(0, std::memory_order_relaxed);
		return taken;
	}

	ScenePassWakeBatch::ScenePassWakeBatch()
	{
		++wakeBatchDepth;
	}

	ScenePassWakeBatch::~ScenePassWakeBatch()
	{
		if (--wakeBatchDepth == 0)
			WakeScenePassBits(std::exchange(wakeBatched, 0u));
	}

}

namespace SceneRenderer::Scene
{
	void Coordinator::StartScenePump()
	{
		// Never destroyed. The lane is the scene work's alone, so a long pass never holds up the frame's builds.
		static auto* pump = &::RenderGraph::Frame::MakeLane(
			{ "DCLF scene pass", ::RenderGraph::Frame::Executor::Scene, org::async::TaskDispatch::Controlled },
			[this] { ScenePass(); });
		// A returned retirement does not wake, since that could wake a pass whose drop returns the next one.
		scenePump.store(pump, std::memory_order_release);
		Snapshot::Holders::SetWaker(Snapshot::Holders::Side::SceneLane, [] { WakeScenePass(SceneWake::Holders); });
		// Catches what was pushed before the pump existed.
		WakeScenePass(SceneWake::Attach);
	}

	void Coordinator::SetScenePassMode(bool a_full)
	{
		passesFull.store(a_full, std::memory_order_release);
	}

	bool Coordinator::LeftWorld()
	{
		namespace H = ::Snapshot::Holders;
		return H::Left(H::Scope::World) && !H::EndsDue(H::Scope::World, H::Side::Game);
	}

	void Coordinator::RetiredReturned()
	{
		Get().WakeLeftWorld();
	}

	void Coordinator::WakeLeftWorld()
	{
		if (LeftWorld())
			WakeScenePass(SceneWake::Detach);
	}

	Coordinator::ScenePumpState Coordinator::DescribeScenePump() const
	{
		ScenePumpState state;
		const auto now = GetTickCount64();
		state.passThread = passThread.load(std::memory_order_acquire);
		std::string pass = "none running";
		if (state.passThread)
			pass = std::format("running on thread {} for {:.1f} s", state.passThread, (now - passStartTick.load(std::memory_order_relaxed)) / 1000.0);
		const auto ended = passEndTick.load(std::memory_order_relaxed);
		std::string lane = "no lane";
		if (const auto* pump = scenePump.load(std::memory_order_acquire)) {
			const auto st = pump->GetStats();
			lane = std::format("epochs requested {} drained {}, runner {}, idle {}, notifications {} ({} coalesced), drains {}, handoff retries {} resubmissions {}, "
							   "delayed {} armed {}, rejected {}",
				st.requestedEpoch, st.drainedEpoch, st.runnerActive ? "active" : "inactive", pump->IsIdle(), st.notifications, st.coalescedNotifications, st.drainPasses,
				st.handoffRetries, st.handoffResubmissions, st.delayedRequests, st.delayedArmed, st.rejected);
		}
		state.text = std::format("scene pump: pass {}; last pass ended {}; queued wake reasons {:#x}, loading {}; lane: {}", pass,
			ended ? std::format("{:.1f} s ago", (now - ended) / 1000.0) : std::string("never"), scenePassReasons.load(std::memory_order_relaxed),
			scenePassesLoading.load(std::memory_order_relaxed), lane);
		return state;
	}

	void Coordinator::ScenePass()
	{
		DCLF_ZONE("CS.DCLF.ScenePass");
		passStartTick.store(GetTickCount64(), std::memory_order_relaxed);
		passThread.store(GetCurrentThreadId(), std::memory_order_release);
		// Cleared on every way out of the pass, a throw past the handler included.
		struct PassEnd
		{
			~PassEnd()
			{
				passEndTick.store(GetTickCount64(), std::memory_order_relaxed);
				passThread.store(0, std::memory_order_release);
			}
		} passEnd;
		// Take the sources before anything else. This pairs with WakeScenePassBits' fence.
		const std::uint32_t sources = scenePassReasons.exchange(0, std::memory_order_acq_rel);
		std::atomic_thread_fence(std::memory_order_seq_cst);
		passSources = sources;
		passTookFrameInputs = false;
		passDeferred = false;
		const std::uint64_t publishedBefore = pumpStats.published;
		const auto start = std::chrono::steady_clock::now();
		const std::uint64_t eventsOnlyBefore = pumpStats.eventsOnly;
		// On the lane no engine memory may be read without a lease.
		sceneWorkThread = true;
		const bool marked = Snapshot::CopyGroup::sceneWork;
		Snapshot::CopyGroup::sceneWork = true;
		// Inputs posted after this belong to the next pass, and their post wakes it.
		TakeFrameInputs();
		try {
			passGlobals = sceneInputs.globals ? sceneInputs.globals : NoFrameGlobals();
			FrameGlobals::Scope scope(passGlobals);
			// The whole pass reads the toggles its frame inputs carried, never the frame's or the live ones.
			ToggleSnapshotScope toggles(&passSnapshot.toggles);
			RunSceneWork();
			// This lane owns the census state.
			DCLF::Diagnostics::Notify<DCLF::Diagnostics::ScenePoint::SceneLaneWork>();
			Snapshot::Holders::Service(Snapshot::Holders::Side::SceneLane);
		} catch (const std::exception& e) {
			::RenderGraph::Fatal("DCLF scene pass", fmt::format("it threw: {}", e.what()));
		}
		Snapshot::CopyGroup::sceneWork = marked;
		const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
		auto& ps = pumpStats;
		ps.passMs.push_back(ms);
		++ps.passes;
		// A pass counts under every source it took.
		const bool changed = ps.published != publishedBefore || passDeferred;
		for (std::uint32_t s = 0; s < static_cast<std::uint32_t>(SceneWake::Count); ++s)
			if ((sources >> s) & 1u) {
				++ps.bySource[s];
				ps.unchangedBySource[s] += changed ? 0u : 1u;
			}
		if (!sources) {
			++ps.bySource[static_cast<std::size_t>(SceneWake::Count)];
			ps.unchangedBySource[static_cast<std::size_t>(SceneWake::Count)] += changed ? 0u : 1u;
		}
		if (ps.eventsOnly == eventsOnlyBefore) {
			ps.fullMs += ms;
			ps.fullMaxMs = (std::max)(ps.fullMaxMs, ms);
		}
		if (!ps.any || sceneFrame != ps.lastFrame) {
			if (!ps.any)
				ps.firstFrame = sceneFrame;
			ps.any = true;
			ps.lastFrame = sceneFrame;
			++ps.framesWithPass;
			ps.passesThisFrame = 0;
		}
		ps.maxPassesInFrame = (std::max)(ps.maxPassesInFrame, ++ps.passesThisFrame);
		TracyPlot("CS.DCLF.ScenePassMs", ms);
		{
			// The snapshot builder may publish for the frame now.
			DCLF_ZONE("CS.DCLF.Scene.NoteScenePassDone");
			IndirectDraws::Get().NoteScenePassDone(sceneFrame);
		}
		DCLF_ZONE_NAMED(passReportsZone, "CS.DCLF.Scene.PassReports", true);
		DCLF::Diagnostics::Notify(DCLF::Diagnostics::ScenePassReport{ *this, sceneFrame });
		ReportMoverGate();
		ReportPublicationPacing();
	}

	void Coordinator::ReportPublicationPacing()
	{
		const std::uint32_t window = sceneFrame / DCLF::Reports::Interval();
		if (window == paceWindow)
			return;
		paceWindow = window;
		auto& p = paceStats;
		if (p.passes) {
			const double frames = static_cast<double>((std::max)(p.frames, 1u));
			const double publications = static_cast<double>((std::max)(p.published, std::uint64_t(1)));
			const auto reason = [&](PublishReason a_why) { return p.byReason[static_cast<std::size_t>(a_why)]; };
			logger::info("[DCLF] publication pacing (W3: a publication only once the snapshot builder took the last, or for the frame's pass): {} full passes over {} frames "
						 "({:.2f} a frame, max {}), {} publications ({:.2f} a frame, max {}; {} the frame's pass, {} the last taken, {} the first), {} passes deferred "
						 "({} folded into a later publication); claims {} replayed ({:.1f} keys each), {} copied whole, {} shared again; tables' whole-copied rest "
						 "{:.3f} ms a publication",
				p.passes, p.frames, static_cast<double>(p.passes) / frames, p.maxPasses, p.published, static_cast<double>(p.published) / frames, p.maxPublished,
				reason(PublishReason::Frame), reason(PublishReason::Taken), reason(PublishReason::First), p.deferred, p.folded,
				p.claimsReplayed, static_cast<double>(p.claimsKeys) / static_cast<double>((std::max)(p.claimsReplayed, std::uint64_t(1))), p.claimsWhole,
				p.claimsShared, p.restMs / publications);
			static constexpr std::array<const char*, std::tuple_size_v<decltype(PublishKey::words)> + 2> kKeyNames{ "tables generation", "change log",
				"geometry log", "material log", "extras log", "version counter", "constants stamp", "family stamps", "objects", "geometries", "pipelines",
				"materials", "entry candidates", "commit toggles", "pipelines applied", "lookups", "catalog" };
			std::string moved;
			for (std::size_t w = 0; w < kKeyNames.size(); ++w)
				if (p.keyMoved[w])
					moved += fmt::format("{}{} {}", moved.empty() ? "" : ", ", kKeyNames[w], p.keyMoved[w]);
			static constexpr std::array<const char*, 10> kDeltaNames{ "joined", "placement plan", "plans held", "shading named", "seed requests",
				"switches applied", "switch resync", "retired imports", "class member changes", "component deltas" };
			static constexpr std::array<const char*, 6> kLookupsNames{ "instance", "versions/generation", "shadow/shared", "material log", "changes",
				"chunk writes" };
			std::string deltas, lookupsWords;
			for (std::size_t d = 0; d < kDeltaNames.size(); ++d)
				if (p.deltaPending[d])
					deltas += fmt::format("{}{} {}", deltas.empty() ? "" : ", ", kDeltaNames[d], p.deltaPending[d]);
			for (std::size_t w = 0; w < kLookupsNames.size(); ++w)
				if (p.lookupsMoved[w])
					lookupsWords += fmt::format("{}{} {}", lookupsWords.empty() ? "" : ", ", kLookupsNames[w], p.lookupsMoved[w]);
			logger::info("[DCLF] publication causes (the passes that needed one, each cause counted): {} forced or first, {} set applications, {} set snapshot "
						 "or node sets, {} deltas ({}), {} publish key moved ({}; lookups: {})",
				p.neededBy[0], p.neededBy[1], p.neededBy[2], p.neededBy[3], deltas.empty() ? "none" : deltas, p.neededBy[4],
				moved.empty() ? "none" : moved, lookupsWords.empty() ? "none" : lookupsWords);
			const double columns = static_cast<double>(p.replayColumns + p.replaySkipped);
			logger::info("[DCLF] publication replay (W6: the logs collected once, the columns and records by jobs, the nearest pooled snapshot): per publication {:.1f} "
						 "log entries for {:.1f} object slots, {:.1f} material-log entries for {:.1f} records; slot columns {:.1f} copied in {:.1f} runs, {:.1f}% skipped (no "
						 "cause covers them); {} of {} replays on the pool, {} snapshots nearer than the first free; replay {:.3f} ms a publication; pass fixed cost: forward "
						 "pipelines counted {} times ({} kept), waiting slots compacted {} times ({} kept)",
				static_cast<double>(p.replayLogEntries) / publications, static_cast<double>(p.replaySlots) / publications,
				static_cast<double>(p.replayMaterialEntries) / publications, static_cast<double>(p.replayMaterials) / publications,
				static_cast<double>(p.replayColumns) / publications, static_cast<double>(p.replayRuns) / publications,
				columns > 0.0 ? 100.0 * static_cast<double>(p.replaySkipped) / columns : 0.0, p.replayPooled, p.published, p.replayNearer, p.replayMs / publications,
				p.forwardCounted, p.forwardKept, p.waitingCompacted, p.waitingKept);
		}
		const std::uint32_t lastFrame = p.lastFrame;
		p = {};
		p.lastFrame = lastFrame;
	}

	bool Coordinator::PublicationDue(PublishReason& a_why) const
	{
		// Otherwise a publication posted now would only replace the last one in the work slot. The pass defers and its changes stay pending.
		if (!publishedKeyValid || !publicationSequence)
			return a_why = PublishReason::First, true;
		if (passTookFrameInputs || (passSources & (1u << static_cast<std::uint32_t>(SceneWake::FrameInput))))
			return a_why = PublishReason::Frame, true;
		if (IndirectDraws::Get().SnapshotWorkTaken() >= publicationSequence)
			return a_why = PublishReason::Taken, true;
		return false;
	}

	void Coordinator::ReportMoverGate()
	{
		// The coordinator's clock may skip frame numbers.
		const std::uint32_t window = sceneFrame / DCLF::Reports::Interval();
		if (window == moverGateWindow)
			return;
		moverGateWindow = window;
		auto& g = moverGateStats;
		if (g.perFrameWalks) {
			const double walks = static_cast<double>(g.perFrameWalks);
			logger::info("[DCLF] mover gate (the light path by event, the plan as a delta): {} per-frame walks ({} ungated); per walk {:.1f} per-frame entries taken, "
						 "{:.1f} left for want of an event; placement set {} movers, "
						 "{} roots ({} still); {} plans ({} with written slots, {} with the set changed; {} candidates the same as the last), {} per-frame walks made none; "
						 "mirror updates classifying again {} nodes, {} geometries",
				g.perFrameWalks, g.ungatedWalks, static_cast<double>(g.due) / walks, static_cast<double>(g.skipped) / walks, moverSet.size(),
				movingRoots.size() + stillRoots.size(), stillRoots.size(), g.plans, g.plansWritten, g.plansChanged, g.candidatesSame, g.perFrameWithoutPlan, g.mirrorNodes,
				g.mirrorGeometries);
		}
		g = {};
	}

	bool Coordinator::DeltasPending() const
	{
		return !publicationJoined.empty() || placementPlanReady || !placementPlansHeld.empty() || !shadingNamed.empty() ||
		       !componentSeedRequests.empty() || !switchesApplied.empty() || switchResync || !retiredImports.empty() ||
		       tables.ClassMemberChangesPending() || !componentDeltaRequests.empty();
	}

	Coordinator::PublishKey Coordinator::CurrentPublishKey() const
	{
		PublishKey key;
		key.words = { tablesGeneration, tables.changeLog.End(), tables.geometryLog.End(), tables.materialLog.End(), tables.extrasBlockLog.End(),
			tables.versionCounter, tables.constantsStamp, tables.families.StampSum(), tables.objects.size(), tables.geometries.size(),
			tables.pipelines.size(), tables.materials.size(), entryCandidatesGeneration, setCommitToggles,
			constantsPostStats.pipelinesApplied };
		key.lookups = lookups.ChangeKey();
		key.catalog = lookupsCatalog.get();
		return key;
	}

	bool Coordinator::PublicationNeeded()
	{
		// A pass that changed none of these publishes nothing, and the last publication's snapshot stands.
		const PublishKey key = CurrentPublishKey();
		const std::array<bool, 5> causes{ !publishedKeyValid || publishForced, !setApply.empty(), setSnapshotDirty, DeltasPending(),
			!(key == publishedKey) };
		bool needed = false;
		for (std::size_t c = 0; c < causes.size(); ++c)
			if (causes[c]) {
				needed = true;
				++paceStats.neededBy[c];
			}
		if (!needed) {
			++pumpStats.unchanged;
			return false;
		}
		if (causes[3]) {
			const std::array<bool, 10> deltas{ !publicationJoined.empty(), static_cast<bool>(placementPlanReady), !placementPlansHeld.empty(),
				!shadingNamed.empty(), !componentSeedRequests.empty(), !switchesApplied.empty(), switchResync, !retiredImports.empty(),
				tables.ClassMemberChangesPending(), !componentDeltaRequests.empty() };
			for (std::size_t d = 0; d < deltas.size(); ++d)
				paceStats.deltaPending[d] += deltas[d];
		}
		if (causes.back() && publishedKeyValid) {
			for (std::size_t w = 0; w < key.words.size(); ++w)
				paceStats.keyMoved[w] += key.words[w] != publishedKey.words[w];
			paceStats.keyMoved[key.words.size()] += key.lookups != publishedKey.lookups;
			for (std::size_t w = 0; w < key.lookups.size(); ++w)
				paceStats.lookupsMoved[w] += key.lookups[w] != publishedKey.lookups[w];
			paceStats.keyMoved[key.words.size() + 1] += key.catalog != publishedKey.catalog;
		}
		return true;
	}

	void Coordinator::NotePublished()
	{
		publishedKey = CurrentPublishKey();
		publishedKeyValid = true;
		publishForced = false;
	}

}

namespace SceneRenderer::Scene
{
	bool Coordinator::RegisterHolders()
	{
		namespace H = ::Snapshot::Holders;
		// The scene lane's end empties every World row here, at its first pass after the end, or starts their release.
		void (*const endTables)() = [] { Get().EndWorldTables(); };
		// Out of the world nothing is tracked, so the uncategorized pins hold every geometry the mirror still records: a category that
		// appears again walks those records and takes their references from the pins.
		H::SetRecordCheck(H::Side::SceneLane, [] {
			const auto& c = Get();
			H::RecordCheck check;
			for (const auto& [key, pin] : c.uncategorizedPins)
				if (!c.mirror.Recorded(key))
					++check.pinsWithoutRecord;
			c.mirror.ForEachGeometryKey([&](const void* a_key) {
				if (!c.uncategorizedPins.contains(a_key))
					++check.recordsWithoutPin;
			});
			for (const auto& [geometry, entry] : c.tracked)
				if (c.mirror.Geometry(geometry) && !c.uncategorizedPins.contains(geometry))
					--check.recordsWithoutPin;
			return check;
		});
		H::Register({ .name = "DCLF.Coordinator.Tracked", .bound = H::Bound::World, .side = H::Side::SceneLane,
			.count = [] { return H::Count{ .items = Get().tracked.size() }; },
			.holds = "a tracked geometry: its geometry, property, layer property, source and fade node references", .end = endTables, .endSide = H::Side::SceneLane, .order = H::EndOrder::SceneTables });
		H::Register({ .name = "DCLF.Coordinator.UncategorizedPins", .bound = H::Bound::Record, .side = H::Side::SceneLane,
			.count = [] { return H::Count{ .items = Get().uncategorizedPins.size() }; }, .holds = "a mirrored object's pin, under no category" });
		H::Register({ .name = "DCLF.Coordinator.WorldSwitches", .bound = H::Bound::Record, .side = H::Side::SceneLane,
			.count = [] { return H::Count{ .items = Get().worldSwitches.size() }; }, .holds = "a switch node's reference" });
		H::Register({ .name = "DCLF.Coordinator.PassPins", .bound = H::Bound::Frame, .side = H::Side::SceneLane,
			.count = [] { return H::Count{ .items = Get().batchPins.size() + Get().categoryWalkPins.size() }; },
			.holds = "a raw pointer valid while a batch is applied; zero between passes" });
		// The mirror's: an attach waits for its parent's record across a world's end, as the records themselves do.
		H::Register({ .name = "DCLF.Coordinator.Unparented", .bound = H::Bound::Record, .side = H::Side::SceneLane,
			.count = [] { return H::Count{ .items = Get().unparented.size() }; }, .holds = "an attach root waiting for its parent's record" });
		H::Register({ .name = "DCLF.SceneMirror.Records", .bound = H::Bound::Record, .side = H::Side::SceneLane,
			.count = [] { return H::Count{ .items = Get().mirror.RecordCount() }; }, .holds = "a node or geometry record (raw keys, no references)" });
		H::Register({ .name = "DCLF.Coordinator.OpenRetirement", .bound = H::Bound::World, .side = H::Side::SceneLane,
			.count = [] {
				const auto& open = Get().retirement.Open();
				return H::Count{ .items = open.slots.size() + open.imports.size() + open.references.size() + open.owners.size() + open.plain.size() };
			},
			.holds = "what the current pass retired: slots, imports, references, owners", .end = endTables, .endSide = H::Side::SceneLane, .order = H::EndOrder::SceneTables });
		H::Register({ .name = "DCLF.Coordinator.RetirementChain", .bound = H::Bound::World, .side = H::Side::Any,
			.count = [] {
				const auto stats = Get().retirement.GetStats();
				return H::Count{ .items = stats.liveNodes + stats.returned };
			},
			.holds = "a published retirement batch still named by a publication, or returned and not recycled", .end = endTables, .endSide = H::Side::SceneLane, .order = H::EndOrder::SceneTables });
		H::Register({ .name = "DCLF.Coordinator.PlacementPlans", .bound = H::Bound::World, .side = H::Side::SceneLane,
			.count = [] {
				// Only movers and roots hold references. Out of the world a plan of the slots the table reset released (numbers only) waits
				// for the next world's first publication.
				const auto& c = Get();
				const auto named = [](const std::shared_ptr<PlacementPlan>& a_plan) -> std::size_t { return a_plan ? a_plan->movers.size() + a_plan->roots.size() : 0; };
				std::size_t items = named(c.placementPlan) + named(c.placementPlanReady);
				for (const auto& held : c.placementPlansHeld)
					items += named(held);
				return H::Count{ .items = items };
			},
			.holds = "a placement plan's mover or root (its geometry and root references)", .end = endTables, .endSide = H::Side::SceneLane, .order = H::EndOrder::SceneTables });
		H::Register({ .name = "DCLF.Coordinator.RetiredImports", .bound = H::Bound::World, .side = H::Side::SceneLane,
			.count = [] { return H::Count{ .items = Get().retiredImports.size() }; }, .holds = "an import for the next publication's deltas", .end = endTables, .endSide = H::Side::SceneLane, .order = H::EndOrder::SceneTables });
		H::Register({ .name = "DCLF.Coordinator.TablesHeld", .bound = H::Bound::World, .side = H::Side::SceneLane,
			.count = [] {
				const auto& c = Get();
				std::size_t held = 0;
				for (const auto& pooled : c.tablesPool)
					held += pooled.use_count() > 1 && pooled != c.publishedTables ? 1 : 0;
				// The published tables are the coordinator's own current ones. Out of the world a pass publishes empty ones.
				return H::Count{ .items = held };
			},
			.holds = "scene tables an older publication still names", .end = endTables, .endSide = H::Side::SceneLane, .order = H::EndOrder::SceneTables });
		H::Register({ .name = "DCLF.Coordinator.CategoryTaken", .bound = H::Bound::World, .side = H::Side::SceneLane,
			.count = [] {
				// Out of the world the capture taken is an empty one, which holds nothing.
				const auto& taken = Get().categoryTaken;
				return H::Count{ .items = taken ? taken->nodes.size() + taken->roots.size() + taken->pins.size() : 0u };
			},
			.holds = "a category node, root or pin of the capture last taken", .end = endTables, .endSide = H::Side::SceneLane, .order = H::EndOrder::SceneTables });
		H::Register({ .name = "DCLF.Coordinator.MaterialOwners", .bound = H::Bound::World, .side = H::Side::SceneLane,
			.count = [] {
				std::size_t held = 0;
				for (const auto& owner : Get().materialOwners)
					held += owner ? 1 : 0;
				return H::Count{ .items = held };
			},
			.holds = "a material slot's material reference", .end = endTables, .endSide = H::Side::SceneLane, .order = H::EndOrder::SceneTables });
		H::Register({ .name = "DCLF.Coordinator.MaterialViewPins", .bound = H::Bound::World, .side = H::Side::SceneLane,
			.count = [] {
				std::size_t live = 0;
				for (const auto& pins : Get().materialViewPins)
					live += pins ? 1 : 0;
				return H::Count{ .items = live };
			},
			.holds = "a material slot's texture views", .end = endTables, .endSide = H::Side::SceneLane, .order = H::EndOrder::SceneTables });
		H::Register({ .name = "DCLF.EngineReleases.Publications", .bound = H::Bound::World, .side = H::Side::Any,
			.count = [] {
				const auto pushed = EngineReleases::pushedThrough.load(std::memory_order_relaxed);
				const auto released = EngineReleases::releasedThrough.load(std::memory_order_relaxed);
				return H::Count{ .items = pushed > released ? pushed - released : 0 };
			},
			.holds = "a publication whose retired batch reached the engine lane and is not released yet (a stamp gap, not an object count)", .end = endTables, .endSide = H::Side::SceneLane, .order = H::EndOrder::SceneTables });
		return true;
	}

	namespace
	{
		[[maybe_unused]] const bool g_coordinatorHolders = Coordinator::RegisterHolders();
	}
}
