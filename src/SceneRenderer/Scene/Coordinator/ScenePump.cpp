// Scene passes run on the scene lane, one at a time, whenever a producer wakes the pump. The frame never kicks or joins them.

#include "Internal.h"
#include "SceneRenderer/Scene/FrameView/FrameView.h"
#include "Utils/Zones.h"

#include "RenderGraph/Async/Lanes.h"
#include "RenderGraph/Fatal.h"
#include "SceneRenderer/Observe/ReportEvents.h"
#include "SceneRenderer/Render/IndirectDraws.h"
#include "SceneRenderer/Scene/SceneWake.h"
#include "SceneRenderer/Shading/FrameGlobals.h"
#include "Snapshot/Holders.h"
#include "Snapshot/Publication.h"

#include <ORGModuleServices/Async/SerializedTaskPump.h>

#include <algorithm>
#include <format>

namespace SceneRenderer
{
	namespace
	{
		// Never destroyed, since a wake may come while the process tears down.
		std::atomic<org::async::SerializedTaskPump*> scenePump{ nullptr };
		// Any set bit means a pass is queued, so a producer whose bit is already set leaves the Notify to the one that set it.
		std::atomic<std::uint32_t> scenePassReasons{ 0 };
		std::atomic<bool> scenePassesLoading{ false };
		// For a stall report: the running pass's thread (0 between passes), GetTickCount64 at its start, and the last pass's end.
		std::atomic<std::uint32_t> passThread{ 0 };
		std::atomic<std::uint64_t> passStartTick{ 0 };
		std::atomic<std::uint64_t> passEndTick{ 0 };
		thread_local std::uint32_t wakeBatchDepth = 0;
		thread_local std::uint32_t wakeBatched = 0;

		void WakeScenePassBits(std::uint32_t a_bits)
		{
			auto* pump = scenePump.load(std::memory_order_acquire);
			if (!pump || !a_bits)
				return;
			// Pairs with the fence ScenePass makes after taking the reasons: either that pass's drains see the push, or this read sees the reasons
			// taken and this wake queues the next pass.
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
		// A load pushes thousands of events a frame, so they drain once a Present instead.
		if (IsEngineEvent(a_source) && scenePassesLoading.load(std::memory_order_relaxed))
			return;
		// The engine sets and undoes these for its own views inside the render, so the frame's next pass takes them. An attach, a detach or a
		// switch still wakes.
		const bool renderToggle = a_source == SceneWake::Hidden || a_source == SceneWake::Leaf || a_source == SceneWake::PropertyUpdate ||
		                          a_source == SceneWake::AlphaUpdate || a_source == SceneWake::PropertyEvent;
		if (renderToggle && Snapshot::GameHalfRuns())
			return;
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
		// In the world a returned retirement does not wake, since that could wake a pass whose drop returns the next one.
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
		return H::WorldLeft() && !H::EndsDue(H::Side::Game);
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
			lane = std::format(
				"epochs requested {} drained {}, runner {}, idle {}, notifications {} ({} coalesced), drains {}, handoff retries {} resubmissions {}, "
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
		// Before anything else. Pairs with WakeScenePassBits' fence.
		passSources = scenePassReasons.exchange(0, std::memory_order_acq_rel);
		std::atomic_thread_fence(std::memory_order_seq_cst);
		passTookFrameInputs = false;
		const auto start = std::chrono::steady_clock::now();
		// On the lane no engine memory may be read without a lease.
		sceneWorkThread = true;
		// Inputs posted after this belong to the next pass, and their post wakes it.
		TakeFrameInputs();
		try {
			passGlobals = sceneInputs.globals ? sceneInputs.globals : NoFrameGlobals();
			FrameGlobals::Scope scope(passGlobals);
			RunSceneWork();
			DCLF::Diagnostics::Notify<DCLF::Diagnostics::ScenePoint::SceneLaneWork>();
			Snapshot::Holders::Service(Snapshot::Holders::Side::SceneLane);
		} catch (const std::exception& e) {
			::RenderGraph::Fatal("DCLF scene pass", fmt::format("it threw: {}", e.what()));
		}
		const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
		if (!pumpStats.passes++)
			pumpStats.firstFrame = sceneFrame;
		pumpStats.ms += ms;
		pumpStats.maxMs = (std::max)(pumpStats.maxMs, ms);
		TracyPlot("CS.DCLF.ScenePassMs", ms);
		{
			DCLF_ZONE("CS.DCLF.Scene.NoteScenePassDone");
			IndirectDraws::Get().NoteScenePassDone(sceneFrame);
		}
		DCLF_ZONE_NAMED(passReportsZone, "CS.DCLF.Scene.PassReports", true);
		DCLF::Diagnostics::Notify(DCLF::Diagnostics::ScenePassReport{ *this, sceneFrame });
	}

	bool Coordinator::PublicationDue() const
	{
		// Between two worlds no frame would adopt it, and its deltas would go unread. The next world's first frame input wakes a pass, which
		// publishes them.
		if (!::Snapshot::Holders::Current(passWorld))
			return false;
		// Otherwise a publication posted now would only replace the last one in the work slot. Its changes stay pending.
		if (!publishedKey || !publicationSequence)
			return true;
		// The frame's own pass, or the builder took the last publication.
		return passTookFrameInputs || (passSources & (1u << static_cast<std::uint32_t>(SceneWake::FrameInput))) ||
		       IndirectDraws::Get().SnapshotWorkTaken(publicationSequence);
	}

	bool Coordinator::DeltasPending() const
	{
		return !placementPlansReady.empty() || !shadingNamed.empty() ||
		       !componentSeedRequests.empty() || !retiredImports.empty() ||
		       tables.ClassMemberChangesPending() || !componentDeltaRequests.empty();
	}

	Coordinator::PublishKey Coordinator::CurrentPublishKey() const
	{
		return {
			.tablesGeneration = tablesGeneration,
			.changeLog = tables.changeLog.End(),
			.geometryLog = tables.geometryLog.End(),
			.materialLog = tables.materialLog.End(),
			.extrasLog = tables.extrasBlockLog.End(),
			.versionCounter = tables.versionCounter,
			.familyStamps = tables.families.StampSum(),
			.objects = tables.objects.size(),
			.geometries = tables.geometries.size(),
			.pipelines = tables.pipelines.size(),
			.materials = tables.materials.size(),
			.entryRoots = entryRootsGeneration,
			.streamRows = tables.streamStamp,
			.lookups = lookups.ChangeKey(),
			.catalog = lookupsCatalog.get(),
		};
	}

	bool Coordinator::PublicationNeeded()
	{
		if (!publishedKey || publishForced || setSnapshotDirty || DeltasPending() || !(CurrentPublishKey() == publishedKey))
			return true;
		// What waits is in no table. An object that is refused while it waits changes only this.
		RefreshPending();
		if (setPendingChanged)
			return true;
		++pumpStats.unchanged;
		return false;
	}

	void Coordinator::NotePublished()
	{
		publishedKey = CurrentPublishKey();
		publishedWorld = passWorld;
		publishForced = false;
	}

	bool Coordinator::RegisterHolders()
	{
		namespace H = ::Snapshot::Holders;
		// The scene lane's end empties every World row here, at its first pass after the end, or starts their release.
		void (*const endTables)() = [] { Get().EndWorldTables(); };
		// Every record has a record pin and every pin a record: a category that appears again takes its references from them.
		H::SetRecordCheck(H::Side::SceneLane, [] {
			const auto& c = Get();
			H::RecordCheck check;
			for (const auto& [key, pin] : c.recordPins)
				if (!c.mirror.Recorded(key))
					++check.pinsWithoutRecord;
			c.mirror.ForEachGeometryKey([&](const void* a_key) {
				if (!c.recordPins.contains(a_key))
					++check.recordsWithoutPin;
			});
			return check;
		});
		H::Register({ .name = "DCLF.Coordinator.Tracked", .bound = H::Bound::World, .side = H::Side::SceneLane, .count = [] { return H::Count{ .items = Get().tracked.size() }; }, .holds = "a tracked geometry: its geometry, property, layer property, source and fade node references", .end = endTables, .endSide = H::Side::SceneLane, .order = H::EndOrder::SceneTables });
		H::Register({ .name = "DCLF.Coordinator.RecordPins", .bound = H::Bound::Record, .side = H::Side::SceneLane, .count = [] { return H::Count{ .items = Get().recordPins.size() }; }, .holds = "a mirrored object's pin, until the mirror lets go of its record" });
		H::Register({ .name = "DCLF.Coordinator.EffectDataShapes", .bound = H::Bound::World, .side = H::Side::SceneLane, .count = [] { return H::Count{ .items = Get().effectDataShapes.size() }; }, .holds = "a tracked geometry whose property has effect data", .end = endTables, .endSide = H::Side::SceneLane, .order = H::EndOrder::SceneTables });
		H::Register({ .name = "DCLF.Coordinator.WorldSwitches", .bound = H::Bound::Record, .side = H::Side::SceneLane, .count = [] { return H::Count{ .items = Get().worldSwitches.size() }; }, .holds = "a switch node's reference" });
		H::Register({ .name = "DCLF.Coordinator.PassPins", .bound = H::Bound::Frame, .side = H::Side::SceneLane, .count = [] { return H::Count{ .items = Get().batchPins.size() }; }, .holds = "a raw pointer valid while a batch is applied; zero between passes" });
		// The mirror's: an attach waits for its parent's record across a world's end, as the records themselves do.
		H::Register({ .name = "DCLF.Coordinator.Unparented", .bound = H::Bound::Record, .side = H::Side::SceneLane, .count = [] { return H::Count{ .items = Get().unparented.size() }; }, .holds = "an attach root waiting for its parent's record" });
		H::Register({ .name = "DCLF.SceneMirror.Records", .bound = H::Bound::Record, .side = H::Side::SceneLane, .count = [] { return H::Count{ .items = Get().mirror.RecordCount() }; }, .holds = "a node or geometry record (raw keys, no references)" });
		H::Register({ .name = "DCLF.Coordinator.OpenRetirement", .bound = H::Bound::World, .side = H::Side::SceneLane, .count = [] {
						 const auto& open = Get().retirement.Open();
						 return H::Count{ .items = open.slots.size() + open.imports.size() + open.references.size() + open.owners.size() + open.plain.size() };
					 },
			.holds = "what the current pass retired: slots, imports, references, owners",
			.end = endTables,
			.endSide = H::Side::SceneLane,
			.order = H::EndOrder::SceneTables });
		// Bound to the publications that name its nodes, not to the world: the main menu's scene publishes too.
		H::Register({ .name = "DCLF.Coordinator.RetirementChain", .bound = H::Bound::Frame, .side = H::Side::Any, .count = [] {
						 const auto stats = Get().retirement.GetStats();
						 return H::Count{ .items = stats.liveNodes + stats.returned };
					 },
			.holds = "a published retirement batch still named by a publication, or returned and not recycled" });
		// Any count but zero is a leak: far more versions were published since than frames can be in flight.
		H::Register({ .name = "DCLF.Coordinator.VersionsLeftBehind", .bound = H::Bound::Frame, .side = H::Side::Any, .count = [] {
						 const auto [items, oldest] = ::Snapshot::VersionHolds::Get().LeftBehind();
						 return H::Count{ .items = items, .oldest = oldest ? oldest->version.load(std::memory_order_relaxed) : 0 }; }, .watch = true, .holds = "a scene version still held long after newer ones replaced it (oldest: its publication)", .who = [] { return ::Snapshot::VersionHolds::DescribeOldest(); } });
		H::Register({ .name = "DCLF.Coordinator.PlacementPlans", .bound = H::Bound::World, .side = H::Side::SceneLane, .count = [] {
						 // Only movers and roots hold references. Out of the world a plan of the released slots (numbers only) waits for the next world's first
						 // publication.
						 const auto& c = Get();
						 const auto named = [](const std::shared_ptr<PlacementPlan>& a_plan) -> std::size_t { return a_plan ? a_plan->movers.size() + a_plan->roots.size() : 0; };
						 std::size_t items = named(c.placementPlan);
						 for (const auto& plan : c.placementPlansReady)
							 items += named(plan);
						 return H::Count{ .items = items };
					 },
			.holds = "a placement plan's mover or root (its geometry and root references)",
			.end = endTables,
			.endSide = H::Side::SceneLane,
			.order = H::EndOrder::SceneTables });
		H::Register({ .name = "DCLF.Coordinator.RetiredImports", .bound = H::Bound::World, .side = H::Side::SceneLane, .count = [] { return H::Count{ .items = Get().retiredImports.size() }; }, .holds = "an import for the next publication's deltas", .end = endTables, .endSide = H::Side::SceneLane, .order = H::EndOrder::SceneTables });
		H::Register({ .name = "DCLF.Coordinator.TablesHeld", .bound = H::Bound::World, .side = H::Side::SceneLane, .count = [] {
						 const auto& c = Get();
						 std::size_t held = 0;
						 for (const auto& pooled : *c.tablesPool)
							 held += pooled.snapshot.use_count() > 1 && pooled.snapshot != c.publishedTables ? 1 : 0;
						 // The published tables are the coordinator's own current ones. The world's end lets go of them.
						 return H::Count{ .items = held };
					 },
			.holds = "scene tables an older publication still names",
			.end = endTables,
			.endSide = H::Side::SceneLane,
			.order = H::EndOrder::SceneTables });
		H::Register({ .name = "DCLF.Coordinator.CategoryTaken", .bound = H::Bound::World, .side = H::Side::SceneLane, .count = [] {
						 // Out of the world the capture taken is an empty one, which holds nothing.
						 const auto& taken = Get().categoryTaken;
						 return H::Count{ .items = taken ? taken->nodes.size() + taken->roots.size() + taken->pins.size() : 0u };
					 },
			.holds = "a category node, root or pin of the capture last taken",
			.end = endTables,
			.endSide = H::Side::SceneLane,
			.order = H::EndOrder::SceneTables });
		H::Register({ .name = "DCLF.Coordinator.MaterialOwners", .bound = H::Bound::World, .side = H::Side::SceneLane, .count = [] {
						 std::size_t held = 0;
						 for (const auto& owner : Get().materialOwners)
							 held += owner ? 1 : 0;
						 return H::Count{ .items = held };
					 },
			.holds = "a material slot's material reference",
			.end = endTables,
			.endSide = H::Side::SceneLane,
			.order = H::EndOrder::SceneTables });
		H::Register({ .name = "DCLF.Coordinator.MaterialViewPins", .bound = H::Bound::World, .side = H::Side::SceneLane, .count = [] {
						 std::size_t live = 0;
						 for (const auto& pins : Get().materialViewPins)
							 live += pins ? 1 : 0;
						 return H::Count{ .items = live };
					 },
			.holds = "a material slot's texture views",
			.end = endTables,
			.endSide = H::Side::SceneLane,
			.order = H::EndOrder::SceneTables });
		return true;
	}

	namespace
	{
		[[maybe_unused]] const bool g_coordinatorHolders = Coordinator::RegisterHolders();
	}
}
