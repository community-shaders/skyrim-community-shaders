// The frame start and hand-over, and load screens. The game half's, except what StepRender and AdoptInstalledFrame start.

#include "SceneRenderer/Scene/FrameView/FrameView.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/Native/RenderThread.h"
#include "SceneRenderer/EngineAccess/Capture/SceneCapture.h"
#include "SceneRenderer/EngineAccess/SceneClock.h"
#include "SceneRenderer/Extensions/ShadingFields.h"
#include "SceneRenderer/Extensions/ShadowViews.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelines.h"
#include "SceneRenderer/Observe/Hooks.h"
#include "SceneRenderer/Observe/SceneEvents.h"
#include "SceneRenderer/Render/IndirectDraws.h"
#include "SceneRenderer/Render/LoadHold.h"
#include "SceneRenderer/Settings/Toggles.h"
#include "SceneRenderer/Shading/FrameGlobals.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/Holders.h"
#include "Snapshot/Publication.h"
#include "Snapshot/Retire.h"
#include "Utils/MenuState.h"
#include "Utils/Zones.h"

namespace SceneRenderer
{
	/** @brief DCLF's first claims are installed. Render thread. */
	bool DrawsWorld()
	{
		return !Scene::FrameView::Get().NotDrawingYet();
	}

	bool EpochsRun()
	{
		return DrawsWorld() && !LoadHold::Active();
	}
}

namespace SceneRenderer::Scene
{
	FrameView& FrameView::Get()
	{
		static FrameView view;
		return view;
	}

	void FrameView::BeginFrame()
	{
		gameStep = stepCounter.fetch_add(1, std::memory_order_acq_rel) + 1;
		// The Lighting shader first, since the globals' material sources read it.
		CaptureLightingShader();
		CaptureProjectedTextures();
		frameGlobals = FrameGlobals::Capture();
		PostFrameInputs();
	}

	void FrameView::StepRender(std::uint32_t a_ticketStep, bool a_first)
	{
		std::uint32_t expected = a_ticketStep;
		// A first render keeps its ticket's step only while the counter still stands there. A repeat, or a render after another step, takes the next.
		if (!a_first || !stepCounter.compare_exchange_strong(expected, a_ticketStep, std::memory_order_acq_rel))
			renderStep = stepCounter.fetch_add(1, std::memory_order_acq_rel) + 1;
		else
			renderStep = a_ticketStep;
		renderSerial.fetch_add(1, std::memory_order_acq_rel);
		SceneRenderer::SceneClock::Set(renderStep);
	}

	bool FrameView::GameSide()
	{
		if (t_gameHalf)
			return true;
		if (!RenderGraph::Engine::Native::RenderThread::Running() || !FrameAnchors::IsMainThread())
			return false;
		// Only the game thread gets here, so the flag needs no atomics.
		static bool logged = false;
		if (!std::exchange(logged, true))
			logger::info("[DCLF] the game thread reads DCLF's frame state outside the game half while the render thread runs; it reads the game half's");
		return true;
	}

	void FrameView::PostFrameInputs()
	{
		auto inputs = std::make_unique<FrameInputs>();
		inputs->globals = frameGlobals;
		inputs->frame = gameStep;
		// The game half has bound none yet here, and the render owner's latest moves on its thread.
		inputs->membershipWitness = frameGlobals->membershipWitness;
		inputs->verdictsGeneration = verdictsRequested;
		channels.frameInputs.Post(std::move(inputs));
		postedStep.store(gameStep, std::memory_order_release);
		WakeScenePass(SceneWake::FrameInput);
	}

	std::uint64_t FrameView::InstalledSequence() const
	{
		const auto* publication = InstalledPublication();
		return publication ? publication->sequence : 0;
	}

	std::shared_ptr<const RetirementNode> FrameView::InstalledRetirement() const
	{
		const auto* publication = InstalledPublication();
		return publication ? publication->retirementHold.Shared() : nullptr;
	}

	std::shared_ptr<const FrameView::InstalledFrame> FrameView::TakeInstalledFrame()
	{
		auto frame = std::make_shared<InstalledFrame>();
		frame->publication = installed;
		frame->tables = acceptedTables;
		frame->lookups = frameLookups;
		frame->catalog = frameCatalog;
		frame->tablesGeneration = frameTablesGeneration;
		frame->entryRoots = frameEntryRoots;
		frame->claims = frameClaims.Load();
		frame->notDrawing = NotDrawingYet();
		frame->stops = stopsApplied;
		return frame;
	}

	void FrameView::AdoptInstalledFrame(std::shared_ptr<const InstalledFrame> a_frame)
	{
		if (!a_frame || a_frame == renderFrame)
			return;
		renderClaims.Publish(a_frame->claims);
		DrawPipelines::Get().HoldCatalog(a_frame->catalog, false);
		// The replaced frame may hold the last reference to a publication: it goes through the frame lane, like the tickets.
		if (renderFrame)
			Snapshot::Retire::AfterThisFrame(Snapshot::Retire::Lane::Frame, renderFrame.Take());
		renderFrame = std::move(a_frame);
	}

	void FrameView::HandOverAtFrameStart(std::shared_ptr<const void> a_adopted)
	{
		DCLF_ZONE("CS.DCLF.Scene.HandOverAtFrameStart");
		ApplyAskedStops();
		// A snapshot remade for the installed publication brings no new one.
		auto adopted = std::static_pointer_cast<const ScenePublication>(std::move(a_adopted));
		const bool fresh = adopted && (!installed || adopted->sequence > installed->sequence);
		// The log also holds publications the builder skipped.
		using Log = org::async::PublicationLog<PublicationDeltas>;
		Log::Node* at = deltasCursor ? deltasCursor : channels.publicationLog.First();
		const std::uint64_t upTo = fresh ? adopted->sequence : (installed ? installed->sequence : 0);
		auto append = [](auto& a_to, auto& a_from) {
			a_to.insert(a_to.end(), std::make_move_iterator(a_from.begin()), std::make_move_iterator(a_from.end()));
			a_from.clear();
		};
		for (Log::Node* next = Log::Next(at); next && next->value.publication <= upTo; next = Log::Next(at)) {
			at = next;
			auto& deltas = at->value;
			if (!::Snapshot::Holders::Current(deltas.stamp)) {
				// An ended world's entry, published after its end: unread. Frames in flight may still read its retired imports.
				Snapshot::Retire::AfterThisFrame(Snapshot::Retire::Lane::Frame, std::make_shared<PublicationDeltas>(std::move(deltas)));
				continue;
			}
			append(framePlans, deltas.plans);
			append(frameShading, deltas.shading);
			if (frameComponentSeeds.size() < deltas.componentSeeds.size())
				frameComponentSeeds.resize(deltas.componentSeeds.size());
			for (std::size_t c = 0; c < deltas.componentSeeds.size(); ++c)
				append(frameComponentSeeds[c], deltas.componentSeeds[c]);
			if (!deltas.retiredImports.empty()) {
				retiredImportCount.fetch_add(deltas.retiredImports.size(), std::memory_order_relaxed);
				retiredImports.Push(new RetiredImports{ .imports = std::exchange(deltas.retiredImports, {}) });
			}
			for (std::size_t c = 0; c < deltas.classMembers.size(); ++c) {
				if (!deltas.classMembers[c].empty())
					Extensions::ForwardClassMembers(static_cast<Api::EntryClass>(c), deltas.classMembers[c]);
				deltas.classMembers[c].clear();
			}
			if (frameComponentDeltas.size() < deltas.componentDeltas.size())
				frameComponentDeltas.resize(deltas.componentDeltas.size());
			for (std::size_t c = 0; c < deltas.componentDeltas.size(); ++c)
				append(frameComponentDeltas[c], deltas.componentDeltas[c]);
		}
		deltasCursor = at;
		if (fresh) {
			channels.publicationLog.Release(at);
			TracyPlot("CS.DCLF.InstallDelayFrames", static_cast<std::int64_t>(SceneStep() - adopted->commitFrame));
			ReturnPublication(installed.Take());
			installed = std::move(adopted);
			installPending = true;
		}
		// All from one publication, so indices match the set versions it binds.
		acceptedTables = installed ? installed->tables : nullptr;
		frameLookups = installed ? installed->lookups : nullptr;
		frameCatalog = installed ? installed->catalog : nullptr;
		frameTablesGeneration = installed ? installed->tablesGeneration : 0u;
		DrawPipelines::Get().HoldCatalog(frameCatalog, t_gameHalf);
		if (installed)
			frameEntryRoots = installed->entryRoots;
	}

	void FrameView::InstallClaims()
	{
		if (!installed)
			return;
		// No claim is withdrawn while DCLF draws. The first installation, and the first after a stop, need no new publication.
		const bool first = !drawingStarted.exchange(true, std::memory_order_acq_rel) || std::exchange(stopped, false);
		if (!first && !installPending)
			return;
		installPending = false;
		PublishFrameClaims(installed->claims);
	}

	void FrameView::StopDrawing()
	{
		// The render side stops now, and the game half withdraws the claims at its next frame start. Asked even while this side does not draw, since
		// a ticket made meanwhile may install the claims again. On the main thread off the render side the stop applies here. A loading screen's
		// thread that has no adopted frame leaves it to the game half, which owns that state.
		const bool renderSide = RenderSide();
		renderClaims.Publish(nullptr);
		stopsAsked.fetch_add(1, std::memory_order_acq_rel);
		if (!renderSide && FrameAnchors::IsMainThread())
			ApplyAskedStops();
	}

	void FrameView::LeaveWorldGameSide()
	{
		StopDrawing();
		ReturnPublication(installed.Take());
		acceptedTables.reset();
		frameLookups.reset();
		frameCatalog.reset();
		frameEntryRoots.reset();
		// The plans no frame took name the world's geometries and roots. The engine lane lets go of them on the main thread.
		for (auto& plan : std::exchange(framePlans, {}))
			Snapshot::Retire::PushOwner(std::move(plan));
		// Frames in flight may still read the retired imports.
		if (auto imports = TakeRetiredImports(); !imports.empty())
			Snapshot::Retire::AfterThisFrame(Snapshot::Retire::Lane::Frame, std::make_shared<const std::vector<std::shared_ptr<const void>>>(std::move(imports)));
		frameShading.clear();
		frameComponentSeeds.clear();
		frameComponentDeltas.clear();
		LeaveWorldCategories();
		frameTablesGeneration = 0;
		PublishFrameClaims(nullptr);
		// The coordinator's clear would reach the extensions only at the next world's first handover, and until then their members keep the
		// world's geometries. The log's entries for the old world go below, unread.
		static constexpr Api::ClassMemberChange kClear{ .clear = true };
		for (std::size_t c = 0; c < Extensions::kPublishedEntryClasses; ++c)
			Extensions::ForwardClassMembers(static_cast<Api::EntryClass>(c), { &kClear, 1 });
		DropLeftWorldDeltas();
	}

	void FrameView::DropLeftWorldDeltas()
	{
		if (!::Snapshot::Holders::WorldLeft())
			return;
		using Log = org::async::PublicationLog<PublicationDeltas>;
		Log::Node* at = deltasCursor ? deltasCursor : channels.publicationLog.First();
		bool dropped = false;
		for (Log::Node* next = Log::Next(at); next; next = Log::Next(at)) {
			at = next;
			// The plans' last references run the engine's destructors, and frames in flight may still read the retired imports.
			Snapshot::Retire::AfterThisFrame(Snapshot::Retire::Lane::Frame, std::make_shared<PublicationDeltas>(std::move(at->value)));
			dropped = true;
		}
		if (!dropped)
			return;
		deltasCursor = at;
		channels.publicationLog.Release(at);
	}

	void FrameView::LeaveWorldRenderSide()
	{
		renderClaims.Publish(nullptr);
		if (renderFrame)
			Snapshot::Retire::AfterThisFrame(Snapshot::Retire::Lane::Frame, renderFrame.Take());
	}

	void FrameView::ApplyAskedStops()
	{
		const std::uint64_t asked = stopsAsked.load(std::memory_order_acquire);
		if (asked == std::exchange(stopsApplied, asked) || !drawingStarted.load(std::memory_order_acquire) || stopped)
			return;
		stopped = true;
		PublishFrameClaims(nullptr);
	}

	void FrameView::PublishFrameClaims(std::shared_ptr<const SetSnapshot> a_claims)
	{
		frameClaims.Publish(std::move(a_claims));
	}

	void FrameView::ReturnPublication(std::shared_ptr<const ScenePublication>&& a_publication)
	{
		// The coordinator drops it, so nothing is retired here. Only the coordinator writes the table pool.
		channels.retiredPublications.Push(std::move(a_publication));
	}

	void FrameView::ClearAdoptedDeltas()
	{
		for (auto& deltas : frameComponentDeltas)
			deltas.clear();
	}

	bool FrameView::LoadingMenuOpen()
	{
		return Util::MenuState::Open(Util::MenuState::Menu::Loading);
	}

	namespace
	{
		LoadPhase PhaseOf(bool a_menuOpen)
		{
			const bool menuHeld = LoadHold::MenuHeld();
			return a_menuOpen && !menuHeld        ? LoadPhase::Loading :
			       menuHeld || LoadHold::Active() ? LoadPhase::Held :
			                                        LoadPhase::None;
		}
	}

	LoadPhase FrameView::LoadPhaseNow()
	{
		return PhaseOf(LoadingMenuOpen());
	}

	LoadPhase FrameView::LoadPhaseIn(const Snapshot::FrameSnapshot* a_frame)
	{
		return PhaseOf(a_frame && a_frame->menus.loading);
	}

	bool FrameView::NoteLoadingScreen(bool a_loading)
	{
		// A load tears down and rebuilds TES::objRoot, so a live walk under a load screen gives stale or garbage pointers. A load that one of the
		// update's jobs runs begins and ends between two frames, so no frame sees its screen: note it as begun, then as ended.
		const auto epoch = Snapshot::LoadEpoch();
		if (std::exchange(loadEpochNoted, epoch) != epoch && !a_loading && !loadingPosted)
			(void)NoteLoadingScreen(true);
		if (!a_loading) {
			if (std::exchange(loadingPosted, false)) {
				channels.loadingSeen.store(false, std::memory_order_release);
				SetScenePassLoading(false);
				WakeScenePass(SceneWake::LoadDrain);
			}
			return false;
		}
		if (!std::exchange(loadingPosted, true)) {
			channels.loadingSeen.store(true, std::memory_order_release);
			// The job from before the load is not resumed, since it names the torn-down world.
			loadSinceCapture = true;
			categoryCapturePending = true;
			channels.worldCatchUpWanted.store(true, std::memory_order_release);
		}
		// The set names geometry from the cell being torn down. The first frame after the load installs the claims again, also when no newer
		// publication came.
		PublishFrameClaims(nullptr);
		installPending = true;
		// A load pushes thousands of events a frame, so they wake no pass. One pass applies them once a Present and frame start.
		SetScenePassLoading(true);
		WakeScenePass(SceneWake::LoadDrain);
		return true;
	}

	const SceneTables* FrameView::NewestTables() const
	{
		const auto* publication = InstalledPublication();
		return publication ? publication->tables.get() : nullptr;
	}

	bool FrameView::MapHidesWorld() const
	{
		const auto* publication = InstalledPublication();
		return FrameGlobals::Current().mapHidesWorld && publication && publication->mapHidesWorld;
	}
}

namespace SceneRenderer
{
	bool InNativeGameHalf()
	{
		return Scene::FrameView::InGameHalf();
	}
}

namespace SceneRenderer::Scene
{
	bool FrameView::RegisterHolders()
	{
		namespace H = ::Snapshot::Holders;
		void (*const endRender)() = [] { Get().LeaveWorldRenderSide(); };
		auto endedByGame = [](H::Row a_row) {
			a_row.end = [] { Get().LeaveWorldGameSide(); };
			a_row.order = H::EndOrder::FrameViewGame;
			H::Register(a_row);
		};
		endedByGame({ .name = "DCLF.FrameView.Installed", .bound = H::Bound::World, .side = H::Side::Game, .count = [] { return H::Count{ .items = Get().installed ? 1u : 0u }; }, .holds = "the installed scene publication" });
		endedByGame({ .name = "DCLF.FrameView.Tables", .bound = H::Bound::World, .side = H::Side::Game, .count = [] {
						 const auto& v = Get();
						 return H::Count{ .items = (v.acceptedTables ? 1u : 0u) + (v.frameLookups ? 1u : 0u) + (v.frameCatalog ? 1u : 0u) + (v.frameEntryRoots ? 1u : 0u) };
					 },
			.holds = "the frame's accepted tables, lookups, catalog and entry roots" });
		endedByGame({ .name = "DCLF.FrameView.Deltas", .bound = H::Bound::World, .side = H::Side::Game, .count = [] {
						 const auto& v = Get();
						 std::size_t seeds = 0;
						 for (const auto& component : v.frameComponentSeeds)
							 seeds += component.size();
						 return H::Count{ .items = v.framePlans.size() + v.frameShading.size() + seeds };
					 },
			.holds = "a taken delta: a placement plan, a shading item or a component seed" });
		endedByGame({ .name = "DCLF.FrameView.RetiredImports", .bound = H::Bound::World, .side = H::Side::Any, .count = [] {
						 return H::Count{ .items = Get().retiredImportCount.load(std::memory_order_relaxed) };
					 },
			.holds = "an import retired by a publication, waiting for a render commit" });
		endedByGame({ .name = "DCLF.FrameView.PublicationLog", .bound = H::Bound::World, .side = H::Side::Game, .count = [] {
						 std::size_t entries = 0;
						 using Log = org::async::PublicationLog<PublicationDeltas>;
						 for (Log::Node* at = Log::Next(Channels::Get().publicationLog.First()); at; at = Log::Next(at))
							 ++entries;
						 return H::Count{ .items = entries };
					 },
			.holds = "a publication's deltas in the log: plans, shading items, seeds, retired imports" });
		H::Register({ .name = "DCLF.FrameView.RenderSide", .bound = H::Bound::World, .side = H::Side::Render, .count = [] {
						 const auto& v = Get();
						 return H::Count{ .items = (v.renderFrame ? 1u : 0u) + (v.renderClaims.Read() ? 1u : 0u) };
					 },
			.holds = "the render side's installed frame and claims",
			.end = endRender,
			.endSide = H::Side::Render,
			.order = H::EndOrder::FrameViewRender });
		endedByGame({ .name = "DCLF.FrameView.CategoryCaptures", .bound = H::Bound::World, .side = H::Side::Game, .count = [] {
						 const auto& v = Get();
						 const auto named = [](const CategoryCapture& a_capture) { return a_capture.nodes.size() + a_capture.roots.size() + a_capture.pins.size(); };
						 std::size_t items = 0;
						 for (const auto& held : v.categoryCapturesHeld)
							 items += held ? named(*held) : 0;
						 if (v.categoryCapture && (v.categoryCapturesHeld.empty() || v.categoryCapturesHeld.back() != v.categoryCapture))
							 items += named(*v.categoryCapture);
						 return H::Count{ .items = items };
					 },
			.holds = "a category node, root or pin a category capture names" });
		return true;
	}

	namespace
	{
		[[maybe_unused]] const bool g_frameViewHolders = FrameView::RegisterHolders();
	}
}
