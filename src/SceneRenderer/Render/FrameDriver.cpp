#include "SceneRenderer/Render/FrameDriver.h"
#include "RenderGraph/Native/DeviceLoss.h"
#include "RenderGraph/Native/RenderThread.h"
#include "RenderGraph/Native/WorldPass.h"
#include "SceneRenderer/EngineAccess/Family/EngineDrawFamily.h"
#include "SceneRenderer/Render/FrameTicket.h"
#include "SceneRenderer/Render/LoadHold.h"
#include "SceneRenderer/Render/ScenePost.h"
#include "Snapshot/Holders.h"
#include "Utils/Zones.h"

#include "Deferred.h"
#include "Globals.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/Frame/Variables.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "SceneRenderer/EngineAccess/Capture/AlwaysRender.h"
#include "SceneRenderer/EngineAccess/Capture/LoadedCapture.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/Extensions/ClassifyInputs.h"
#include "SceneRenderer/Extensions/CoordinatorComponents.h"
#include "SceneRenderer/Extensions/DrawFamilies.h"
#include "SceneRenderer/Extensions/EngineEvents.h"
#include "SceneRenderer/Extensions/RootStates.h"
#include "SceneRenderer/Extensions/ShadingFields.h"
#include "SceneRenderer/Extensions/ShadowViews.h"
#include "SceneRenderer/Extensions/Views.h"
#include "SceneRenderer/Gpu/FrameValues.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelines.h"
#include "SceneRenderer/LatePoses/LatePoseOverrides.h"
#include "SceneRenderer/Observe/Hooks.h"
#include "SceneRenderer/Observe/ReportEvents.h"
#include "SceneRenderer/Observe/ReportSchedule.h"
#include "SceneRenderer/Render/Direct/Cull.h"
#include "SceneRenderer/Render/Direct/Sites.h"
#include "SceneRenderer/Render/Epochs/ScheduleExecutor.h"
#include "SceneRenderer/Render/IndirectDraws.h"
#include "SceneRenderer/Scene/Coordinator/Coordinator.h"
#include "SceneRenderer/Scene/Model/Publication.h"
#include "SceneRenderer/Scene/SceneWake.h"
#include "SceneRenderer/Settings/Toggles.h"
#include "SceneRenderer/Shading/FrameGlobals.h"
#include "SceneRenderer/Shading/LightingDescriptors.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/Publication.h"
#include "Snapshot/Retire.h"
#include "State.h"

#include <chrono>
#include <span>

namespace SceneRenderer
{
	namespace
	{
		// The frame whose build point already ran at Renderer::Begin.
		std::uint64_t s_buildPointFrame = 0;
		// Render owner: IndirectDraws::SceneRecordedFrames at the last Begin.
		std::uint64_t s_sceneRecordedSeen = 0;
	}

	FrameTicket::~FrameTicket()
	{
		// The game half took the scene out of the post, but no Begin was handed it. The builder makes the next scene only once this one was
		// taken, and a frame revision with DCLF's epochs waits for a fragment recorded for it, so dropping it would leave both waiting forever.
		// It goes back to the post, unless a newer scene was taken or posted.
		if (scene && !sceneHanded.exchange(true, std::memory_order_acq_rel))
			ScenePost::Return(std::move(*scene));
	}

	// Defined in Scene/FrameView/FrameView.cpp. Whether DCLF's first claims are installed. Render thread.
	bool DrawsWorld();

	void RegisterSceneSource()
	{
		namespace Revision = RenderGraph::Frame::Revision;
		Revision::FragmentSource source;
		source.name = "DCLF's scene";
		// The GPU traces add an epoch to the feature its label names.
		// In the order of DCLF's segments, which come first in the enum.
		static constexpr std::pair<const char*, const char*> kLabels[]{
			{ "CS DCLF: Z-prepass", "CS DCLF: Z-prepass inputs" },
			{ "CS DCLF: main opaque", "CS DCLF: main opaque inputs" },
			{ "CS DCLF: shadow view", "CS DCLF: shadow view inputs" },
			{ "CS DCLF: forward", "CS DCLF: forward inputs" },
			{ "CS DCLF: first person", "CS DCLF: first-person inputs" },
			{ "CS DCLF: terrain bake", "CS DCLF: terrain bake inputs" },
		};
		static_assert(std::size(kLabels) == static_cast<std::size_t>(RenderGraphRuntime::Segment::Declared));
		for (std::uint32_t segment = 0; segment < std::size(kLabels); ++segment) {
			source.segments.push_back(segment);
			source.labels.emplace_back(kLabels[segment]);
		}
		source.atBegin = [] { return FrameDriver::Get().SceneAtBegin(); };
		source.takeBack = [](std::optional<Revision::Fragment>& a_held) { return ScenePost::PassOverEnded(a_held); };
		source.adopt = [](const std::shared_ptr<const void>& a_scene) { IndirectDraws::Get().InstallScene(a_scene); };
		source.drop = [](const std::shared_ptr<const void>& a_scene, Revision::FragmentDrop a_why, std::string_view a_text, std::span<const std::uint32_t> a_epochs) {
			IndirectDraws::Get().DropScene(a_scene, a_why, a_text, a_epochs);
		};
		// Whether a frame ran a DCLF epoch since the last Begin, which holds as every Begin asks. A menu without a scene pass or a load screen posts no scene, so a revision
		// with DCLF's epochs then adopts without one, and DCLF stops (left).
		source.drawing = [] {
			const std::uint64_t runs = IndirectDraws::Get().SceneRecordedFrames();
			const bool ran = std::exchange(s_sceneRecordedSeen, runs) != runs;
			return ran && !Scene::FrameView::Get().NotDrawingYet();
		};
		// A revision left DCLF's scene on old versions, so DCLF draws nothing until its next scene covers a frame.
		source.left = [](std::uint64_t) {
			auto& view = Scene::FrameView::Get();
			if (!view.NotDrawingYet())
				logger::info("[DCLF] frame {}: a frame revision left DCLF's scene on old versions, so nothing of it draws until DCLF's next scene", view.SceneStep());
			view.StopDrawing();
			FrameDriver::Get().NoteStoppedDrawing();
		};
		source.afterAdoption = [] {
			TracyCZoneN(afterScene, "CS.DCLF.AfterSceneStep", true);
			FrameDriver::Get().NoteAdopted(IndirectDraws::Get().AdoptedPublication());
			IndirectDraws::Get().AfterSceneStep();
			IndirectDraws::Get().PublishFamilyRenderState();
			TracyCZoneEnd(afterScene);
		};
		// BeginFrame then skips the build point.
		source.frameStart = [](std::uint64_t a_frame) {
			IndirectDraws::Get().BuildPoint();
			s_buildPointFrame = a_frame;
		};
		source.drawsWorld = [] { return DrawsWorld(); };
		Revision::RegisterFragmentSource(std::move(source));
	}

	namespace
	{
		std::array<TicketPartCapture, kTicketParts> s_ticketParts{};   // set at install
		std::array<TicketPartFold, kTicketParts> s_ticketPartFolds{};  // set at install
	}

	void RegisterTicketPart(TicketPart a_part, TicketPartCapture a_capture, TicketPartFold a_fold)
	{
		s_ticketParts[static_cast<std::size_t>(a_part)] = a_capture;
		s_ticketPartFolds[static_cast<std::size_t>(a_part)] = a_fold;
	}

	namespace
	{
		/** @brief The rendered ticket. The game half may read it only on the thread that renders. */
		const FrameTicket* RenderedTicket()
		{
			if (Scene::FrameView::InGameHalf() && !::FrameAnchors::IsRenderOwner() && RenderGraph::Frame::Driver::MismatchFatal())
				::RenderGraph::Fatal("Drawcall Limit Fix", "the game half read the rendered ticket, which the render thread replaces meanwhile");
			return FrameDriver::Get().Ticket();
		}
	}

	const void* TicketPartOf(TicketPart a_part)
	{
		const auto* ticket = RenderedTicket();
		return ticket ? ticket->parts[static_cast<std::size_t>(a_part)].get() : nullptr;
	}

	std::shared_ptr<const void> TicketPartHeld(TicketPart a_part)
	{
		const auto* ticket = RenderedTicket();
		return ticket ? ticket->parts[static_cast<std::size_t>(a_part)] : nullptr;
	}

	bool TicketUtilityShader()
	{
		const auto* ticket = RenderedTicket();
		return ticket && ticket->utilityShader;
	}

	void IndirectDraws::NoteInputChanged(std::string_view a_what)
	{
		RenderGraph::Frame::Driver::NoteTapError(RenderGraph::Frame::Driver::TapError::ClientInputChanged, RenderGraph::Frame::SegmentId::Count,
			fmt::format("DCLF: {}", a_what));
	}

	FrameDriver& FrameDriver::Get()
	{
		static FrameDriver driver;
		return driver;
	}

	namespace
	{
		/** @brief Render owner. The adopted publication's sequence, 0 for none. */
		std::uint64_t AdoptedSequence()
		{
			const auto adopted = std::static_pointer_cast<const ScenePublication>(IndirectDraws::Get().AdoptedPublication());
			return adopted ? adopted->sequence : 0;
		}
	}

	RenderGraph::Frame::Revision::FragmentOffer FrameDriver::SceneAtBegin()
	{
		RenderGraph::Frame::Revision::FragmentOffer offer{ .runs = true };
		if (expected) {
			// A repeat of the ticket takes nothing.
			if (!expected->sceneHanded.exchange(true, std::memory_order_acq_rel))
				offer.fragment = std::exchange(expected->scene, std::nullopt);
			(void)ScenePost::PassOverStale(offer.fragment);
		} else {
			const auto& snapshot = Snapshot::Current();
			if (snapshot && (snapshot->kind == Snapshot::FrameKind::Loading || snapshot->kind == Snapshot::FrameKind::Movie))
				return {};
			// A scene posted before the world ended would bring it back. The next world update's ticket takes it.
			if (OutOfWorld())
				return {};
			offer.fragment = ScenePost::Take();
		}
		if (offer.fragment)
			IndirectDraws::Get().SceneTaken(offer.fragment->value);
		return offer;
	}

	void FrameDriver::NoteAdopted(std::shared_ptr<const void> a_publication)
	{
		renderAdopted.Publish(std::move(a_publication));
	}

	void FrameDriver::NoteStoppedDrawing()
	{
		coveredLast.store(0, std::memory_order_release);
	}

	std::string FrameDriver::DescribeClaimsGate() const
	{
		const auto& view = Scene::FrameView::Get();
		return fmt::format("not drawing yet {}, installed {}, last coverage {} (stops asked {}, applied {}); {}", view.NotDrawingYet(), view.HasInstalled(),
			coveredLast.load(std::memory_order_acquire), view.StopsAsked(), view.StopsApplied(), IndirectDraws::Get().CoverageState());
	}

	void FrameDriver::SceneFrameStart()
	{
		const TimedPoint timed(frameUs);
		// The posts below wake the coordinator once, at the scope's end.
		ScenePassWakeBatch wakes;
		// A frame on one thread, after its Begin.
		MakeTicket(TicketScene::Adopted);
		EndWorldBefore(*gameTicket);
		RenderTicket(gameTicket);
		// The rest of the game half reads the update's globals, not the render side's adopted ones.
		FrameGlobals::BeginGameHalf(ticket->globals);
		BeginFrame();
	}

	void FrameDriver::SceneGameStart()
	{
		ScenePassWakeBatch wakes;
		MakeTicket(TicketScene::Taken);
		FrameGlobals::BeginGameHalf(gameTicket->globals);
	}

	namespace
	{
		void FoldTicketParts(const FrameTicket& a_old, const FrameTicket& a_fresh)
		{
			for (std::size_t part = 0; part < kTicketParts; ++part)
				if (const auto fold = s_ticketPartFolds[part])
					a_fresh.parts[part] = fold(a_old.parts[part], a_fresh.parts[part]);
		}
	}

	void FrameDriver::TicketSuperseded(const FrameTicket& a_old, const FrameTicket* a_fresh)
	{
		if (!a_fresh) {
			// The scene goes back to the post when a_old retires.
			a_old.partsLeft.store(true, std::memory_order_release);
			return;
		}
		FoldTicketParts(a_old, *a_fresh);
		// The game thread owns both scenes until the publish. A revision may wait for exactly the old one's fragment, so the fresh ticket takes
		// it when it brought none.
		if (a_old.sceneHanded.exchange(true, std::memory_order_acq_rel) || !a_old.scene)
			return;
		if (!a_fresh->scene)
			a_fresh->scene = std::exchange(a_old.scene, std::nullopt);
	}

	void FrameDriver::EndWorldBefore(const FrameTicket& a_ticket)
	{
		namespace H = ::Snapshot::Holders;
		if (H::EndsDue(H::Side::Render) && H::Current(a_ticket.world))
			H::RunEnds(H::Side::Render);
	}

	void FrameDriver::ExpectTicket(std::shared_ptr<const FrameTicket> a_ticket)
	{
		// Before this render's Begin adopts the new world's first scene, which the ends would drop with the old one's.
		if (a_ticket)
			EndWorldBefore(*a_ticket);
		expected = std::move(a_ticket);
	}

	void FrameDriver::SceneRenderStart()
	{
		const TimedPoint timed(frameUs);
		if (!expected)
			::RenderGraph::Fatal("Drawcall Limit Fix", "a routed render's frame start without its ticket");
		RenderTicket(std::exchange(expected, nullptr));
		BeginFrame();
	}

	void FrameDriver::RenderTicket(std::shared_ptr<const FrameTicket> a_ticket)
	{
		if (ticket == a_ticket)
			return;
		// It may be the ticket's last reference, and hold a publication's.
		if (ticket)
			Snapshot::Retire::AfterThisFrame(Snapshot::Retire::Lane::Frame, std::move(ticket));
		ticket = std::move(a_ticket);
	}

	void FrameDriver::MakeTicket(TicketScene a_scene)
	{
		::Snapshot::Holders::BeginWorld();
		auto previous = std::move(gameTicket);
		{
			gameTicket = GameFrameStart(a_scene);
		}
		if (!previous)
			return;
		if (previous->partsLeft.exchange(false, std::memory_order_acq_rel))
			FoldTicketParts(*previous, *gameTicket);
		// It may hold a publication's last reference, so it goes after the newest frame that may have rendered it.
		Snapshot::Retire::AfterThisFrame(Snapshot::Retire::Lane::Frame, std::move(previous));
	}

	std::shared_ptr<const FrameTicket> FrameDriver::GameFrameStart(TicketScene a_scene)
	{
		const Snapshot::EngineReads::CaptureScope capture;
		auto t = std::make_shared<FrameTicket>();
		t->world = ::Snapshot::Holders::WorldStamp();
		// Start a load's hold before anything checks whether a load screen is up.
		LoadHold::OnFrameStart();
		LoadedCapture::Update();
		AlwaysRender::Update();
		auto& scene = Scene::Coordinator::Get();
		auto& view = Scene::FrameView::Get();
		auto& draws = IndirectDraws::Get();
		scene.SetScenePassMode(true);
		// Classifications follow the objects' events, not these inputs, so a change drops them all.
		static Extensions::ClassifyInputSet inputsSeen = Extensions::SampleClassifyInputs();
		if (const auto inputs = Extensions::SampleClassifyInputs(); inputs != std::exchange(inputsSeen, inputs))
			view.RequestVerdictsInvalidated();
		{
			DCLF_ZONE("CS.DCLF.BF.ViewBeginFrame");
			view.BeginFrame();
		}
		t->globals = view.FrameGlobalsOfFrame();
		t->sceneStep = view.SceneStep();
		const FrameGlobals::Scope globals(t->globals);
		if (std::exchange(cutSeen, false))
			draws.NoteCameraCut(t->sceneStep);
		t->utilityShader = CS_ENGINE_READ(Shaders, globals::game::utilityShader) != nullptr;
		{
			// A routed update runs before its render's Begin, so it takes the newest posted fragment for it. Without one the publication the
			// render side adopted last stays.
			DCLF_ZONE("CS.DCLF.BF.Adopt");
			std::shared_ptr<const void> publication;
			if (a_scene == TicketScene::Taken) {
				t->scene = ScenePost::Take();
				publication = t->scene ? draws.PublicationOf(t->scene->value) : renderAdopted.Load();
			} else
				publication = draws.AdoptedPublication();
			view.HandOverAtFrameStart(publication);
		}
		t->publication = view.InstalledSequence();
		// What the views read of the engine for the render half.
		RunViewWork(Api::ViewPoint::FrameStartGame);
		{
			DCLF_ZONE("CS.DCLF.BF.Claims");
			// The first installation, and the first after a stop, waits for a render that covered DCLF's claims epochs since the last stop.
			// Until then nothing of DCLF's scene draws.
			if (view.HasInstalled() && (!view.NotDrawingYet() || coveredLast.load(std::memory_order_acquire) == view.StopsApplied() + 1))
				view.InstallClaims();
			// Release the LOD gates the installed publications flipped.
			Extensions::ComponentsAdopt(view.AdoptedDeltas());
			view.ClearAdoptedDeltas();
		}
		// Switch catch-ups write engine memory, so they go before the culls.
		{
			if (!view.NoteLoadingScreen(t->globals->loading))
				view.ServeFrameRequests();
		}
		TracyCZoneN(bfFamilies, "CS.DCLF.BF.SourcesAndFamilies", true);
		// Before the frame values' inputs are taken.
		{
			DCLF_ZONE("CS.DCLF.BF.DecideDrawFamilies");
			draws.DecideDrawFamilies(view.SceneStep());
		}
		TracyCZoneEnd(bfFamilies);
		{
			DCLF_ZONE("CS.DCLF.BF.TakeFrameValueInputs");
			// Before TakeShadingItems, which empties the changes this reads.
			auto fields = Extensions::CaptureShadingFields(view);
			t->latePlan = LatePoses::PrepareFrame();
			auto plans = view.TakePlacementPlans();
			auto shading = view.TakeShadingItems();
			FrameValues::CaptureDeriveNodes(shading);
			// First person's rows and palettes must be taken before Main::Draw moves the skeleton into its root's space, whether or not
			// this frame's render covers the root views.
			bool rootViews = false;
			for (std::uint32_t i = 0; i < Extensions::Views().rootCount; ++i)
				rootViews = rootViews || Extensions::ViewRegistered(Extensions::Views().rootViews[i]);
			const auto claims = rootViews ? view.FrameClaims() : nullptr;
			auto samples = FrameValues::Get().TakeRootViews(plans, claims.get());
			// Every render's upload job comes after this one on the frame values' chain.
			t->valuesSample = FrameValues::Get().KickSample(std::move(plans), std::move(shading), std::move(fields), t->globals, std::move(samples));
		}
		{
			t->installed = view.TakeInstalledFrame();
			std::scoped_lock lock(recentTicketsMutex);
			recentTickets[recentTicketNext++ % recentTickets.size()] = t;
		}
		for (std::size_t part = 0; part < kTicketParts; ++part)
			if (const auto take = s_ticketParts[part]) {
				DCLF_ZONE("CS.DCLF.BF.TicketParts");
				t->parts[part] = take();
			}
		return t;
	}

	void FrameDriver::BeginFrame()
	{
		const auto& t = *ticket;
		const bool first = !t.rendered.exchange(true, std::memory_order_acq_rel);
		// A ticket's fragment can be held for a revision still in preparation, or dropped. The render then draws the scene adopted before.
		const bool paired = AdoptedSequence() == t.publication;
		occlusionWanted = occlusionDrawn = 0;
		// Usually ran at Renderer::Begin already. No build may attach later than this.
		if (s_buildPointFrame != RenderGraph::Frame::Driver::Current().frame)
			IndirectDraws::Get().BuildPoint();
		auto& view = Scene::FrameView::Get();
		auto& draws = IndirectDraws::Get();
		// The epochs' once-a-frame guards and commits are keyed by the scene step.
		view.StepRender(t.sceneStep, first);
		// A repeat of the older ticket may have taken a step past the one the game half noted, with the old camera.
		if (::Snapshot::HistoryBreak())
			draws.NoteCameraCut(view.SceneStep());
		view.AdoptInstalledFrame(t.installed);
		FrameGlobals::Adopt(t.globals);
		draws.PostLookupInputs();
		{
			DCLF_ZONE("CS.DCLF.BF.ServeDrawFamilies");
			Extensions::ServeDrawFamilies(view.SceneStep());
		}
		// Before the coverage, which decides whether the views' members are drawn.
		RunViewWork(Api::ViewPoint::FrameStartBeforeCoverage);
		{
			DCLF_ZONE("CS.DCLF.BF.Coverage");
			// While DCLF draws, an uncovered frame is a tap error: the adopted snapshot stays current until a Begin adopts a newer one with
			// its builds.
			const bool covered = draws.DecideCoverage();
			coveredLast.store(covered ? view.StopsAsked() + 1 : 0, std::memory_order_release);
			if (!(covered && view.HasInstalled()) && !view.NotDrawingYet() && !t.globals->loading && paired) {
				// A timeline that reads UINT64_MAX ("GPU completion timeline failed") also means a removed device.
				if (::RenderGraph::Engine::Native::DeviceLoss::Seen()) {
					// Waits for the device's report and tells the player.
					::RenderGraph::Fatal("Drawcall Limit Fix", fmt::format("the GPU device was lost before frame {}", view.SceneStep()));
				}
				if (!RenderGraphRuntime::Get().IsActive())
					::RenderGraph::Fatal("Drawcall Limit Fix", fmt::format("the render graph stopped before frame {}, and DCLF draws only through it once it draws", view.SceneStep()));
				RenderGraph::Frame::Driver::NoteTapError(RenderGraph::Frame::Driver::TapError::Uncovered, RenderGraph::Frame::SegmentId::Count,
					fmt::format("DCLF: frame {} is not covered by the scene it adopted at its Begin: {}", view.SceneStep(), draws.CoverageState()));
			}
		}
		TracyCZoneN(bfKicks, "CS.DCLF.BF.AheadAndKicks", true);
		{
			DCLF_ZONE("CS.DCLF.BF.PostFrameInputs");
			draws.PostFrameInputs();
		}
		{
			DCLF_ZONE("CS.DCLF.BF.RootStatesKick");
			Api::KickRootWriteBack();
		}
		{
			DCLF_ZONE("CS.DCLF.BF.KickVisibilityReadback");
			draws.KickVisibilityReadback();
		}
		TracyCZoneEnd(bfKicks);
		{
			DCLF_ZONE("CS.DCLF.BF.ViewWorkAfterTreeLod");
			RunViewWork(Api::ViewPoint::FrameStartAfterTreeLod);
		}
		{
			DCLF_ZONE("CS.DCLF.BF.FrameValuesKick");
			latePlanKicked = t.latePlan;
			FrameValues::Get().SetLatePoses(latePlanKicked);
			// A repeated render uploads again.
			(void)FrameValues::Get().Kick(t.globals, t.valuesSample);
		}
		{
			DCLF_ZONE("CS.DCLF.BF.MakeFramePayload");
			(void)draws.MakeFramePayload();
		}
	}

	void FrameDriver::DepthCommitted()
	{
		const TimedPoint timed(frameUs);
		// Late poses are parts a plugin hid after the shadow maps. Each upload starts on the plain rows, so every render of the ticket
		// applies them, before the depth epoch. Rows made from a plan that did not hold whole stay unused.
		if (ticket && ticket->latePlan && ticket->latePlan == latePlanKicked)
			FrameValues::Get().UseLatePoses();
		// The depth epoch hosts the view passes, so they draw after its index pool copies. Against the previous frame's pool, a reused slot
		// would read old indices with new vertices and fault the device. If it did not commit, the views run after it with stale inputs and
		// draw nothing.
		bool ran = false;
		const std::function<void()> work = [&] {
			ran = true;
			RunViewWork(Api::ViewPoint::DepthCommitted);
		};
		IndirectDraws::Get().CaptureDepthPass(work);
		if (!ran)
			RunViewWork(Api::ViewPoint::DepthCommitted);
		RunViewWork(Api::ViewPoint::DepthSubmitted);
	}

	void FrameDriver::RunViewWork(Api::ViewPoint a_point)
	{
		const auto& frame = Scene::FrameView::Get();
		const Api::ViewPointContext context{ frame.SceneStep(), &frame.GetTables(), FrameCatalog() };
		const auto point = static_cast<std::size_t>(a_point);
		for (const auto& view : Extensions::Views().views)
			for (const auto run : view.work[point])
				run(context);
	}

	void FrameDriver::NoteUpdate(const ::Snapshot::Events& a_events)
	{
		cutSeen |= a_events.breaksHistory;
	}

	void FrameDriver::GameHalfStart()
	{
		Scene::FrameView::SetGameHalf(true);
	}

	void FrameDriver::GameHalfEnd()
	{
		const Snapshot::EngineReads::CaptureScope capture;
		auto confirmed = LatePoses::ConfirmFrame();
		if (gameTicket)
			gameTicket->latePlan = std::move(confirmed);
		Scene::FrameView::SetGameHalf(false);
		FrameGlobals::EndGameHalf();
	}

	void FrameDriver::PassOver(RenderGraph::Frame::Revision::Fragment&& a_fragment)
	{
		IndirectDraws::Get().ScenePassedOver(a_fragment.value);
		Snapshot::Retire::AfterThisFrame(Snapshot::Retire::Lane::Frame, std::make_shared<RenderGraph::Frame::Revision::Fragment>(std::move(a_fragment)));
	}

	void FrameDriver::LeaveWorld()
	{
		if (::Snapshot::Holders::EndWorld())
			logger::info("[DCLF] the world ended: DCLF lets go of its last world scene");
	}

	bool FrameDriver::OutOfWorld()
	{
		return ::Snapshot::Holders::WorldLeft();
	}

	namespace
	{
		/** @brief Counts an ended world's scene as taken, unless a Begin or a newer ticket got it first. The builder makes no new one until then. */
		void PassOverSceneOf(const FrameTicket& a_ticket)
		{
			if (!a_ticket.sceneHanded.exchange(true, std::memory_order_acq_rel) && a_ticket.scene)
				FrameDriver::Get().PassOver(*std::exchange(a_ticket.scene, std::nullopt));
		}
	}

	void FrameDriver::EndGameTickets()
	{
		auto& driver = Get();
		{
			std::scoped_lock lock(driver.recentTicketsMutex);
			driver.leftTickets = std::exchange(driver.recentTickets, {});
		}
		if (driver.gameTicket) {
			PassOverSceneOf(*driver.gameTicket);
			Snapshot::Retire::AfterThisFrame(Snapshot::Retire::Lane::Frame, std::move(driver.gameTicket));
		}
	}

	void FrameDriver::EndSceneFragment()
	{
		// The world's stamp ended, so this hands the posted scene to the stale path.
		(void)ScenePost::Take();
	}

	namespace
	{
		/** @brief Render side, once the world ended. Drops a ticket's installed frame and scene fragment. */
		void DropWorldOf(const FrameTicket& a_ticket)
		{
			PassOverSceneOf(a_ticket);
			if (a_ticket.installed)
				Snapshot::Retire::AfterThisFrame(Snapshot::Retire::Lane::Frame, a_ticket.installed.Take());
			// A scene already counted as taken.
			if (a_ticket.scene) {
				Snapshot::Retire::AfterThisFrame(Snapshot::Retire::Lane::Frame, std::make_shared<RenderGraph::Frame::Revision::Fragment>(std::move(*a_ticket.scene)));
				a_ticket.scene.reset();
			}
		}
	}

	void FrameDriver::EndRenderTickets()
	{
		auto& driver = Get();
		// No render reads these tickets again before a new world's.
		RecentTickets left;
		{
			std::scoped_lock lock(driver.recentTicketsMutex);
			left = std::exchange(driver.leftTickets, {});
		}
		// Snapshots a parked render thread holds may still keep these.
		for (const auto& ticket : left)
			if (const auto held = ticket.lock())
				DropWorldOf(*held);
		for (auto* held : { &driver.ticket, &driver.expected })
			if (*held) {
				DropWorldOf(**held);
				Snapshot::Retire::AfterThisFrame(Snapshot::Retire::Lane::Frame, std::move(*held));
			}
		driver.renderAdopted.Publish(nullptr);
		driver.coveredLast.store(0, std::memory_order_release);
	}

	void FrameDriver::EndCullFrame()
	{
		Family::RecentOwners::ReleaseAll();
		// These keep the scene's draws and tables until something replaces them, which would last through the menu.
		if (auto cull = Direct::LatestCullFrame()) {
			Direct::DropCullFrame();
			Snapshot::Retire::AfterThisFrame(Snapshot::Retire::Lane::Frame, std::move(cull));
		}
		FrameValues::Get().SetViewBatches(nullptr);
		Direct::KickCpuFrameState(nullptr);
	}

	void FrameDriver::EndWakeScene()
	{
		// Pushed last, so it wakes the scene lane once the frame lane has dropped everything above and returned the leases and references.
		struct WakeScene
		{
			~WakeScene() { Scene::Coordinator::Get().WakeLeftWorld(); }
		};
		Snapshot::Retire::AfterThisFrame(Snapshot::Retire::Lane::Frame, std::make_shared<const WakeScene>());
	}

	void FrameDriver::EndFrame()
	{
		// This Present's own work counts to the next frame.
		lastFrameUs = std::exchange(frameUs, 0.0);
		const TimedPoint timed(frameUs);
		// Only after a frame that draws no world, since a world frame still running may read the scene.
		if (::Snapshot::Holders::EndsDue(::Snapshot::Holders::Side::Render)) {
			const auto kind = RenderGraph::Frame::Driver::Current().kind;
			if (kind != RenderGraph::Frame::Kind::World && kind != RenderGraph::Frame::Kind::FrozenWorld)
				::Snapshot::Holders::RunEnds(::Snapshot::Holders::Side::Render);
		}
		LoadHold::OnFrameEnd();
		Family::RecentOwners::EndFrame();
		Direct::EndFrame();
		TracyCZoneN(efBind, "CS.DCLF.EF.BindAdoptedAndValues", true);
		IndirectDraws::Get().BindAdopted();
		FrameValues::Get().EndFrame();
		TracyCZoneEnd(efBind);
		TracyCZoneN(efReports, "CS.DCLF.EF.Reports", true);
		// Menus and loads hold the frame number still while Presents continue.
		static std::uint32_t reportedFrame = ~0u;
		if (const std::uint32_t frame = Scene::FrameView::Get().SceneStep(); std::exchange(reportedFrame, frame) != frame)
			DCLF::Diagnostics::Notify(DCLF::Diagnostics::RenderThreadReport{ frame });
		// On the render thread each ticket's game half notes it, since it owns the scene pass's load state.
		if (!RenderGraph::Engine::Native::RenderThread::OnRenderThread())
			Scene::FrameView::Get().NoteLoadingScreen(Scene::FrameView::LoadPhaseIn(Snapshot::Current().get()) == Scene::LoadPhase::Loading);
		TracyCZoneEnd(efReports);
	}

	void FrameDriver::BeforeShadowMaps()
	{
		const TimedPoint timed(frameUs);
		IndirectDraws::Get().NoteRevisionInputs();
		IndirectDraws::Get().BeginShadowFrame();
	}

	void FrameDriver::AfterShadowMaps()
	{
		const TimedPoint timed(frameUs);
		const std::uint32_t wanted = std::exchange(occlusionWanted, 0u);
		occlusionDrawn = IndirectDraws::Get().ExecuteShadowFrame(wanted);
		for (std::uint32_t map = 0; map < Extensions::kOcclusionMaps; ++map)
			if ((wanted & ~occlusionDrawn) >> map & 1u)
				LoadHold::NoteUndrawable(LoadHold::View::Occlusion, fmt::format("occlusion map {} was taken for the shadow epoch, which did not draw it", map));
	}

	void FrameDriver::EarlyPrepass()
	{
		const TimedPoint timed(frameUs);
		// Reads none of the coordinator's state.
		Scene::FrameView::Get().PostAccumulateInputs();
	}

	void FrameDriver::Prepass()
	{
		const TimedPoint timed(frameUs);
		Scene::FrameView::Get().RefreshFrameConstants();
	}

	bool FrameDriver::OcclusionReady(std::uint32_t a_map)
	{
		if (a_map >= Extensions::kOcclusionMaps || !Extensions::OcclusionOn(a_map))
			return false;
		const std::uint8_t phase = Extensions::OcclusionMapOf(a_map).phase;
		const auto set = Scene::FrameView::Get().FrameClaims();
		std::string_view missing;
		bool ready = false;
		if (!set || !(set->drawn & phase))
			missing = "the frame's set does not draw its occluders";
		else
			ready = IndirectDraws::Get().OcclusionReady(a_map, missing);
		if (!missing.empty())
			LoadHold::NoteUndrawable(LoadHold::View::Occlusion, fmt::format("occlusion map {} cannot be drawn: {}", a_map, missing));
		occlusionWanted |= ready ? 1u << a_map : 0u;
		return ready;
	}

	bool FrameDriver::OcclusionDrawn(std::uint32_t a_map) const
	{
		return occlusionDrawn >> a_map & 1u;
	}

	void FrameDriver::BeforeOpaquePass()
	{
		const TimedPoint timed(frameUs);
		// The bindings for this frame's colour epoch. Its formats were fixed at setup (DeclaredTargets).
		IndirectDraws::Get().CaptureMainPass();
		DrawPipelines::Get().CaptureInputs();
	}

	void FrameDriver::AfterOpaquePass()
	{
		const TimedPoint timed(frameUs);
		// This must come before Terrain Blending draws its held terrain. After it, a buried object would be missing from what the terrain
		// blended onto, and the terrain's depth writes would fail DCLF's EQUAL test.
		IndirectDraws::Get().ExecuteColour();
	}

	bool FrameDriver::RegisterHolders()
	{
		namespace H = ::Snapshot::Holders;
		H::Register({ .name = "DCLF.FrameTickets", .bound = H::Bound::World, .side = H::Side::Any, .count = [] { return H::Count{ .items = H::Live<FrameTicket>::Alive() }; }, .holds = "a frame ticket: its installed frame, scene and late-pose plan", .end = &EndRenderTickets, .endSide = H::Side::Render, .order = H::EndOrder::RenderTickets });
		H::Register({ .name = "DCLF.FrameDriver.GameTicket", .bound = H::Bound::World, .side = H::Side::Game, .count = [] { return H::Count{ .items = Get().gameTicket ? 1u : 0u }; }, .holds = "the game side's newest ticket", .end = &EndGameTickets, .order = H::EndOrder::GameTickets });
		H::Register({ .name = "DCLF.FrameDriver.RenderTickets", .bound = H::Bound::World, .side = H::Side::Render, .count = [] { return H::Count{ .items = (Get().ticket ? 1u : 0u) + (Get().expected ? 1u : 0u) }; }, .holds = "the render side's ticket and the routed render's expected one", .end = &EndRenderTickets, .endSide = H::Side::Render, .order = H::EndOrder::RenderTickets });
		H::Register({ .name = "DCLF.SceneFragment", .bound = H::Bound::World, .side = H::Side::Any, .count = [] { return H::Count{ .items = ScenePost::Posted() ? 1u : 0u }; }, .holds = "a posted scene snapshot and its publication, not taken", .end = &EndSceneFragment, .order = H::EndOrder::SceneFragment });
		H::Register({ .name = "DCLF.ScenePublication", .bound = H::Bound::World, .side = H::Side::Any, .count = [] { return H::Count{ .items = H::Live<ScenePublication>::Alive() }; }, .holds = "a scene publication: tables, lookups, claims, catalog and its retirement hold", .end = &EndWakeScene, .endSide = H::Side::Render, .order = H::EndOrder::WakeScene });
		return true;
	}

	namespace
	{
		[[maybe_unused]] const bool g_frameDriverHolders = FrameDriver::RegisterHolders();
	}
}
