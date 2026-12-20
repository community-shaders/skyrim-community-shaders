// FrameView's frame start and hand-over: frame inputs posted, the adopted publication installed with the log walked up to it,
// claims installed, and load screens noted. Render thread.

#include "SceneRenderer/Scene/FrameView/FrameView.h"
#include "SceneRenderer/EngineAccess/Capture/SceneCapture.h"
#include "SceneRenderer/EngineAccess/SceneClock.h"
#include "SceneRenderer/EngineAccess/ShellState.h"
#include "SceneRenderer/Extensions/ShadingFields.h"
#include "SceneRenderer/Extensions/ShadowViews.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelines.h"
#include "SceneRenderer/Handoff/EntryOwnership.h"
#include "SceneRenderer/Render/IndirectDraws.h"
#include "SceneRenderer/Render/LoadHold.h"
#include "SceneRenderer/Settings/Toggles.h"
#include "SceneRenderer/Shading/FrameGlobals.h"
#include "SceneRenderer/Observe/Hooks.h"
#include "SceneRenderer/Observe/SceneEvents.h"
#include "Utils/Zones.h"
#include "RenderGraph/Native/Native.h"
#include "RenderGraph/Native/RenderThread.h"
#include "RenderGraph/FrameAnchors.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/Holders.h"
#include "Snapshot/Publication.h"
#include "Snapshot/Retire.h"
#include "Utils/MenuState.h"

namespace SceneRenderer
{
	/** @brief Whether DCLF's first claims are installed. Render thread. */
	bool DrawsWorld()
	{
		return !Scene::FrameView::Get().NotDrawingYet();
	}

	/** @brief A load hold can start inside a frame, before its first clear, and then DCLF's epochs are not submitted. Render thread. */
	bool EpochsRun()
	{
		return DrawsWorld() && !LoadHold::Active();
	}

	/** @brief The main depth is cleared elsewhere too, as in a menu's 3D scene, and only RenderDepth's clear is the Z-prepass's. Render thread. */
	bool InDepthPass()
	{
		return ShellState::Passes().inDepthPass;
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
		// Guest and native's frames on one thread render the step right after: their render half reads it before StepRender.
		if (!t_gameHalf)
			renderStep = gameStep;
		// The frame's engine globals, before anything of the frame reads them.
		const auto captureStart = std::chrono::steady_clock::now();
		// The Lighting shader first, since the globals' material sources read it.
		CaptureLightingShader();
		frameGlobals = FrameGlobals::Capture();
		SceneCapture::SetMainThread(::GetCurrentThreadId());
		if (!t_gameHalf)
			SceneRenderer::SceneClock::Set(gameStep);
		captureNs += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - captureStart).count());
		++captureFrames;
		// Posted after the capture. The post wakes the pump.
		PostFrameInputs();
	}

	void FrameView::StepRender(std::uint32_t a_ticketStep, bool a_first)
	{
		std::uint32_t expected = a_ticketStep;
		// A first render keeps its ticket's step only while the counter still stands there; a repeat, or a render after another step
		// was taken, takes the next.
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
		// The frame's own capture: native's game half has bound none yet here, and the render owner's latest moves on its thread.
		inputs->membershipWitness = frameGlobals->membershipWitness;
		inputs->toggles = Toggles::Get().Active();
		inputs->togglesGeneration = Toggles::Get().Generation();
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

	std::shared_ptr<const void> FrameView::InstalledRetirement() const
	{
		const auto* publication = InstalledPublication();
		return publication ? publication->retirementHold : nullptr;
	}

	std::shared_ptr<const FrameView::InstalledFrame> FrameView::TakeInstalledFrame()
	{
		auto frame = std::make_shared<InstalledFrame>();
		frame->publication = installed;
		frame->tables = acceptedTables;
		frame->lookups = frameLookups;
		frame->catalog = frameCatalog;
		frame->tablesGeneration = frameTablesGeneration;
		frame->entryCandidates = frameEntryCandidates;
		frame->claims = std::atomic_load(&frameClaims);
		frame->toggles = installed ? installed->toggles : Toggles::Get().Active();
		frame->notDrawing = NotDrawingYet();
		frame->stops = stopsApplied;
		return frame;
	}

	void FrameView::AdoptInstalledFrame(std::shared_ptr<const InstalledFrame> a_frame)
	{
		if (!a_frame || a_frame == renderFrame)
			return;
		std::atomic_store(&renderClaims, a_frame->claims);
		DrawPipelines::Get().HoldCatalog(a_frame->catalog, false);
		Toggles::Get().InstallFrame(a_frame->toggles);
		// The replaced frame may hold the last reference to a publication: it goes through the frame lane, like the tickets.
		if (renderFrame)
			Snapshot::Retire::AfterThisFrame(Snapshot::Retire::Lane::Frame, std::move(renderFrame));
		renderFrame = std::move(a_frame);
	}

	void FrameView::HandOverAtFrameStart(std::shared_ptr<const void> a_adopted)
	{
		DCLF_ZONE("CS.DCLF.Scene.HandOverAtFrameStart");
		// Nothing of the coordinator's is read here.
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
				// An ended world's entry, published after its end: unread, and let go on the engine lane, since its plans hold engine
				// references.
				Snapshot::Retire::AfterThisFrame(Snapshot::Retire::Lane::Engine, std::make_shared<PublicationDeltas>(std::move(deltas)));
				continue;
			}
			append(framePlans, deltas.plans);
			append(frameShading, deltas.shading);
			if (frameComponentSeeds.size() < deltas.componentSeeds.size())
				frameComponentSeeds.resize(deltas.componentSeeds.size());
			for (std::size_t c = 0; c < deltas.componentSeeds.size(); ++c)
				append(frameComponentSeeds[c], deltas.componentSeeds[c]);
			append(frameSwitchChanges, deltas.switches);
			frameSwitchResync = frameSwitchResync || std::exchange(deltas.switchResync, false);
			{
				const std::scoped_lock lock(retiredImportsLock);
				append(frameRetiredImports, deltas.retiredImports);
			}
			for (std::size_t c = 0; c < deltas.classMembers.size(); ++c) {
				if (!deltas.classMembers[c].empty())
					Extensions::ForwardClassMembers(static_cast<Api::EntryClass>(c), deltas.classMembers[c]);
				deltas.classMembers[c].clear();
			}
		}
		deltasCursor = at;
		frameSwitchResync = frameSwitchResync || std::exchange(switchResyncNext, false);
		if (fresh) {
			// Never past the frame inputs' cursor.
			const std::uint64_t sequence = adopted->sequence;
			Log::Node* note = notesCursor ? notesCursor : channels.publicationLog.First();
			Log::Node* const bound = deltasCursor ? deltasCursor : channels.publicationLog.First();
			std::uint64_t oldestNs = 0;
			std::uint32_t oldestFrame = 0;
			while (note != bound) {
				Log::Node* next = Log::Next(note);
				if (!next || next->value.publication > sequence)
					break;
				note = next;
				auto& deltas = note->value;
				installNotes.push_back(std::move(deltas.joined));
				if (frameComponentDeltas.size() < deltas.componentDeltas.size())
					frameComponentDeltas.resize(deltas.componentDeltas.size());
				for (std::size_t c = 0; c < deltas.componentDeltas.size(); ++c)
					append(frameComponentDeltas[c], deltas.componentDeltas[c]);
				if (deltas.eventNs && (!oldestNs || deltas.eventNs < oldestNs)) {
					oldestNs = deltas.eventNs;
					oldestFrame = deltas.eventFrame;
				}
			}
			notesCursor = note;
			if (oldestNs) {
				const auto nowNs = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
				IndirectDraws::Get().NoteEventAdoption(nowNs > oldestNs ? static_cast<double>(nowNs - oldestNs) / 1.0e6 : 0.0, SceneStep() >= oldestFrame ? SceneStep() - oldestFrame : 0u);
			}
			channels.publicationLog.Release(note);
			TracyPlot("CS.DCLF.InstallDelayFrames", static_cast<std::int64_t>(SceneStep() - adopted->commitFrame));
			publicationStats.skipped += installed ? sequence - installed->sequence - 1 : 0;
			ReturnPublication(std::move(installed));
			installed = std::move(adopted);
			installPending = true;
			++publicationStats.installed;
		} else {
			++publicationStats.kept;
		}
		// The frame's tables, lookups and catalog all come from one publication, so indices match the set versions it binds.
		acceptedTables = installed ? installed->tables : nullptr;
		frameLookups = installed ? installed->lookups : nullptr;
		frameCatalog = installed ? installed->catalog : nullptr;
		frameTablesGeneration = installed ? installed->tablesGeneration : 0u;
		DrawPipelines::Get().HoldCatalog(frameCatalog, t_gameHalf);
		// A toggle takes effect for the frames with the first publication committed under it, which came with the adopted scene.
		if (installed) {
			Toggles::Get().InstallFrame(installed->toggles);
			frameEntryCandidates = installed->entryCandidates;
		}
	}

	void FrameView::InstallClaims()
	{
		if (!installed)
			return;
		// No claim is withdrawn while DCLF draws. The first installation, and the first after a stop, install the claims whole.
		const bool whole = !drawingStarted.exchange(true, std::memory_order_acq_rel) || std::exchange(stopped, false);
		if (!whole && !installPending)
			return;
		installPending = false;
		auto& ownership = EntryOwnership::Get();
		PublishFrameClaims(installed->claims);
		frameLackingCount = installed->lackingCount;
		if (whole) {
			std::vector<const RE::BSGeometry*> joined;
			for (const auto& [geometry, phases] : installed->claims->phases)
				if (phases & kSetMain)
					joined.push_back(geometry);
			ownership.NoteJoined(joined);
		} else {
			for (const auto& joined : installNotes)
				ownership.NoteJoined(joined);
		}
		installNotes.clear();
	}

	void FrameView::StopDrawing()
	{
		// The render side stops now. The game half withdraws the claims at its next frame start. Asked even while this side does not
		// draw: a ticket the game half made since may install the claims again. Off the render side (guest, or a game half) the stop
		// applies here.
		const bool renderSide = RenderSide();
		const bool drawing = renderSide && !NotDrawingYet();
		std::atomic_store(&renderClaims, std::shared_ptr<const SetSnapshot>{});
		stopsAsked.fetch_add(1, std::memory_order_acq_rel);
		if (!renderSide) {
			ApplyAskedStops();
			return;
		}
		if (drawing)
			logger::info("[DCLF] frame {}: a frame revision left DCLF's scene on old versions, so nothing of it draws until DCLF's next scene", SceneStep());
	}

	void FrameView::LeaveWorldGameSide()
	{
		StopDrawing();
		ReturnPublication(std::move(installed));
		acceptedTables.reset();
		frameLookups.reset();
		frameCatalog.reset();
		frameEntryCandidates.reset();
		// The plans no frame took name the world's geometries and roots. The engine lane lets go of them on the main thread.
		for (auto& plan : std::exchange(framePlans, {}))
			Snapshot::Retire::AfterThisFrame(Snapshot::Retire::Lane::Engine, std::move(plan));
		frameTablesGeneration = 0;
		PublishFrameClaims(nullptr);
		// The coordinator's clear of the class members would reach the extensions only at the next world's first handover, and until
		// then their members keep the world's geometries. The log's entries for the old world go below, unread.
		static constexpr Api::ClassMemberChange kClear{ .clear = true };
		for (std::size_t c = 0; c < Extensions::kPublishedEntryClasses; ++c)
			Extensions::ForwardClassMembers(static_cast<Api::EntryClass>(c), { &kClear, 1 });
		DropLeftWorldDeltas();
	}

	void FrameView::DropLeftWorldDeltas()
	{
		if (const auto world = ::Snapshot::Holders::Epoch(::Snapshot::Holders::Scope::World); !world || (world & 1))
			return;
		using Log = org::async::PublicationLog<PublicationDeltas>;
		Log::Node* at = deltasCursor ? deltasCursor : channels.publicationLog.First();
		bool dropped = false;
		for (Log::Node* next = Log::Next(at); next; next = Log::Next(at)) {
			at = next;
			// The plans' last references run the engine's destructors, so the engine lane lets go of the whole entry.
			Snapshot::Retire::AfterThisFrame(Snapshot::Retire::Lane::Engine, std::make_shared<PublicationDeltas>(std::move(at->value)));
			dropped = true;
		}
		if (!dropped)
			return;
		deltasCursor = notesCursor = at;
		channels.publicationLog.Release(at);
	}

	void FrameView::LeaveWorldRenderSide()
	{
		std::atomic_store(&renderClaims, std::shared_ptr<const SetSnapshot>{});
		LeaveWorldCategories();
		if (renderFrame)
			Snapshot::Retire::AfterThisFrame(Snapshot::Retire::Lane::Frame, std::move(renderFrame));
	}

	void FrameView::ApplyAskedStops()
	{
		const std::uint64_t asked = stopsAsked.load(std::memory_order_acquire);
		if (asked == std::exchange(stopsApplied, asked) || !drawingStarted.load(std::memory_order_acquire) || stopped)
			return;
		stopped = true;
		PublishFrameClaims(nullptr);
		installNotes.clear();
		if (!t_gameHalf)
			logger::info("[DCLF] frame {}: a frame revision left DCLF's scene on old versions, so nothing of it draws until DCLF's next scene", SceneStep());
	}

	void FrameView::PublishFrameClaims(std::shared_ptr<const SetSnapshot> a_claims)
	{
		std::atomic_store(&frameClaims, std::move(a_claims));
	}

	void FrameView::ReturnPublication(std::shared_ptr<const ScenePublication>&& a_publication)
	{
		// The coordinator drops it, so nothing is retired on the render thread. Only the coordinator writes the table pool.
		channels.retiredPublications.Push(std::move(a_publication));
	}

	const SetSnapshot* FrameView::AdoptedClaims() const
	{
		// Before the first installation DCLF draws nothing.
		return !NotDrawingYet() && installed && installed->claims ? installed->claims.get() : nullptr;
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

	bool FrameView::LoadingMenuIn(const Snapshot::FrameSnapshot* a_frame)
	{
		if (!::RenderGraph::Engine::Native::Active())
			return LoadingMenuOpen();
		return a_frame && a_frame->menus.loading;
	}

	bool FrameView::IsLoadingScreenUp()
	{
		return LoadingMenuOpen() && !LoadHold::MenuHeld();
	}

	bool FrameView::LoadingScreenInFrame()
	{
		return LoadingScreenIn(Snapshot::Current().get());
	}

	bool FrameView::LoadingScreenIn(const Snapshot::FrameSnapshot* a_frame)
	{
		return LoadingMenuIn(a_frame) && !LoadHold::MenuHeld();
	}

	bool FrameView::LoadShownIn(const Snapshot::FrameSnapshot* a_frame)
	{
		return LoadingScreenIn(a_frame) || LoadHold::Active() || LoadHold::MenuHeld();
	}

	bool FrameView::LoadShownNow()
	{
		return IsLoadingScreenUp() || LoadHold::Active() || LoadHold::MenuHeld();
	}

	bool FrameView::NoteLoadingScreen(bool a_loading)
	{
		// Nothing may walk the scene graph while a load screen is up. A load tears down and rebuilds TES::objRoot, so a live walk
		// gives a stale or garbage pointer. No table is written while the load is up.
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
			// The first category capture after a load is forced, and the job from before it is not resumed since it names the torn-down world.
			loadSinceCapture = true;
			categoryCapturePending = true;
			channels.worldCatchUpWanted.store(true, std::memory_order_release);
			switchResyncNext = true;
		}
		// The set does not survive a load. It names geometry from the cell being torn down.
		PublishFrameClaims(nullptr);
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
		void (*const endGame)() = [] { Get().LeaveWorldGameSide(); };
		void (*const endRender)() = [] { Get().LeaveWorldRenderSide(); };
		H::Register({ .name = "DCLF.FrameView.Installed", .bound = H::Bound::World, .side = H::Side::Game,
			.count = [] { return H::Count{ .items = Get().installed ? 1u : 0u }; }, .holds = "the installed scene publication", .end = endGame, .order = H::EndOrder::FrameViewGame });
		H::Register({ .name = "DCLF.FrameView.Tables", .bound = H::Bound::World, .side = H::Side::Game,
			.count = [] {
				const auto& v = Get();
				return H::Count{ .items = (v.acceptedTables ? 1u : 0u) + (v.frameLookups ? 1u : 0u) + (v.frameCatalog ? 1u : 0u) + (v.frameEntryCandidates ? 1u : 0u) };
			},
			.holds = "the frame's accepted tables, lookups, catalog and entry candidates", .end = endGame, .order = H::EndOrder::FrameViewGame });
		H::Register({ .name = "DCLF.FrameView.Deltas", .bound = H::Bound::World, .side = H::Side::Game,
			.count = [] {
				const auto& v = Get();
				std::size_t seeds = 0;
				for (const auto& component : v.frameComponentSeeds)
					seeds += component.size();
				return H::Count{ .items = v.framePlans.size() + v.frameShading.size() + seeds };
			},
			.holds = "a taken delta: a placement plan, a shading item or a component seed", .end = endGame, .order = H::EndOrder::FrameViewGame });
		H::Register({ .name = "DCLF.FrameView.RetiredImports", .bound = H::Bound::World, .side = H::Side::Any,
			.count = [] {
				auto& v = Get();
				std::scoped_lock lock(v.retiredImportsLock);
				return H::Count{ .items = v.frameRetiredImports.size() };
			},
			.holds = "an import retired by a publication, waiting for a render commit", .end = endGame, .order = H::EndOrder::FrameViewGame });
		H::Register({ .name = "DCLF.FrameView.PublicationLog", .bound = H::Bound::World, .side = H::Side::Game,
			.count = [] {
				std::size_t entries = 0;
				using Log = org::async::PublicationLog<PublicationDeltas>;
				for (Log::Node* at = Log::Next(Channels::Get().publicationLog.First()); at; at = Log::Next(at))
					++entries;
				return H::Count{ .items = entries };
			},
			.holds = "a publication's deltas in the log: plans, shading items, seeds, retired imports", .end = endGame, .order = H::EndOrder::FrameViewGame });
		H::Register({ .name = "DCLF.FrameView.RenderSide", .bound = H::Bound::World, .side = H::Side::Render,
			.count = [] {
				const auto& v = Get();
				return H::Count{ .items = (v.renderFrame ? 1u : 0u) + (v.renderClaims ? 1u : 0u) };
			},
			.holds = "the render side's installed frame and claims", .end = endRender, .endSide = H::Side::Render, .order = H::EndOrder::FrameViewRender });
		H::Register({ .name = "DCLF.FrameView.CategoryCaptures", .bound = H::Bound::World, .side = H::Side::Render,
			.count = [] {
				// Out of the world one empty capture stays as the current one: it holds nothing.
				const auto& v = Get();
				const auto named = [](const CategoryCapture& a_capture) { return a_capture.nodes.size() + a_capture.roots.size() + a_capture.pins.size(); };
				std::size_t items = 0;
				for (const auto& held : v.categoryCapturesHeld)
					items += held ? named(*held) : 0;
				if (v.categoryCapture && (v.categoryCapturesHeld.empty() || v.categoryCapturesHeld.back() != v.categoryCapture))
					items += named(*v.categoryCapture);
				return H::Count{ .items = items };
			},
			.holds = "a category node, root or pin a category capture names", .end = endRender, .endSide = H::Side::Render, .order = H::EndOrder::FrameViewRender });
		return true;
	}

	namespace
	{
		[[maybe_unused]] const bool g_frameViewHolders = FrameView::RegisterHolders();
	}
}
