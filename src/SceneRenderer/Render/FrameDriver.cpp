// FrameDriver: the render thread's DCLF work at each engine point of the frame.

#include "SceneRenderer/Render/FrameDriver.h"
#include "SceneRenderer/EngineAccess/Family/EngineDrawFamily.h"
#include "SceneRenderer/Render/CameraCuts.h"
#include "SceneRenderer/Render/FrameTicket.h"
#include "SceneRenderer/Render/LoadHold.h"
#include "Utils/Zones.h"
#include "RenderGraph/Native/Native.h"
#include "RenderGraph/Native/RenderThread.h"
#include "RenderGraph/Native/WorldPass.h"
#include "EnginePorts/Targets/EngineTargetSet.h"
#include "StallProbe.h"
#include "Snapshot/Holders.h"

#include "Deferred.h"
#include "SceneRenderer/EngineAccess/Capture/AlwaysRender.h"
#include "SceneRenderer/EngineAccess/Capture/LoadedCapture.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/EngineAccess/RenderThreadBudget.h"
#include "SceneRenderer/Extensions/ClassifyInputs.h"
#include "SceneRenderer/Extensions/CoordinatorComponents.h"
#include "SceneRenderer/Extensions/DrawFamilies.h"
#include "SceneRenderer/Extensions/EngineEvents.h"
#include "SceneRenderer/Extensions/PaletteRows.h"
#include "SceneRenderer/Extensions/PrimaryView.h"
#include "SceneRenderer/Extensions/RootStates.h"
#include "SceneRenderer/Extensions/ShadingFields.h"
#include "SceneRenderer/Extensions/ShadowEpochs.h"
#include "SceneRenderer/Extensions/ShadowViews.h"
#include "SceneRenderer/Extensions/Triggers.h"
#include "SceneRenderer/Extensions/Views.h"
#include "SceneRenderer/Gpu/FrameData.h"
#include "SceneRenderer/Gpu/FrameValues.h"
#include "EnginePorts/Textures/GpuTextures.h"
#include "SceneRenderer/Gpu/Pipelines/DrawPipelines.h"
#include "SceneRenderer/Handoff/EntryOwnership.h"
#include "SceneRenderer/LatePoses/LatePoseOverrides.h"
#include "SceneRenderer/Render/Direct/Cull.h"
#include "SceneRenderer/Render/Direct/Sites.h"
#include "SceneRenderer/Render/Epochs/ScheduleExecutor.h"
#include "SceneRenderer/Render/Epochs/Segments.h"
#include "SceneRenderer/Render/IndirectDraws.h"
#include "SceneRenderer/Render/Shadow/ShadowPoints.h"
#include "SceneRenderer/Scene/Coordinator/Coordinator.h"
#include "SceneRenderer/Scene/Model/Publication.h"
#include "SceneRenderer/Scene/SceneWake.h"
#include "SceneRenderer/Settings/Toggles.h"
#include "SceneRenderer/Shading/FrameGlobals.h"
#include "SceneRenderer/Shading/LightingDescriptors.h"
#include "SceneRenderer/Observe/Hooks.h"
#include "SceneRenderer/Observe/ReportEvents.h"
#include "SceneRenderer/Observe/ReportSchedule.h"
#include "Globals.h"
#include "RenderGraph/Async/Retirement.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/Frame/Variables.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "Snapshot/CopyGroup.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/Publication.h"
#include "Snapshot/Retire.h"
#include "State.h"
#include "Testing/Testing.h"

namespace SceneRenderer
{
	namespace
	{
		// The stall probe records the game half's parts from 1 ms (StallProbe::SlowScope).
		constexpr std::uint32_t kPartUs = 1000;

		double MillisecondsSince(std::chrono::steady_clock::time_point a_start)
		{
			return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - a_start).count();
		}
	}

	namespace
	{
		// The frame whose build point already ran at Renderer::Begin.
		std::uint64_t s_buildPointFrame = 0;
		// DCLF's scene source (RegisterSceneSource).
		RenderGraph::Frame::Revision::FragmentSourceId s_sceneSource = RenderGraph::Frame::Revision::kMaxFragmentSources;
		// Main thread: IndirectDraws::SceneRecordedFrames at the last Begin.
		std::uint64_t s_sceneRecordedSeen = 0;

		// Set while a LatePost posts again, so its scene's second stale pass is let go rather than held back again.
		thread_local bool t_reposting = false;

		/**
		* @brief CS_HOLDERS_STRESS: a stale scene held back by the stress frames and then posted again, as a make that finished after
		* the end posts it. Its stamp is the ended world's, so the post takes it back.
		*/
		struct LatePost
		{
			std::optional<RenderGraph::Frame::Revision::Fragment> fragment;
			~LatePost()
			{
				if (!fragment)
					return;
				t_reposting = true;
				RenderGraph::Frame::Revision::PublishFragment(s_sceneSource, std::move(*fragment));
				t_reposting = false;
			}
		};

		/** @brief The scene source's stale path: a scene of an ended world counts as taken and goes through the frame lane. */
		void StaleScene(RenderGraph::Frame::Revision::Fragment&& a_fragment)
		{
			if (const auto stress = ::Snapshot::Holders::StressFrames(); stress && !t_reposting) {
				auto late = std::make_shared<LatePost>();
				late->fragment = std::move(a_fragment);
				Snapshot::Retire::Push(Snapshot::Retire::Lane::Frame, std::move(late), Snapshot::Retire::NewestFrame() + 2 * stress);
				return;
			}
			FrameDriver::Get().PassOver(std::move(a_fragment));
		}

		/**
		 * @brief The newest scene serial a Begin took, and the scenes retired tickets returned to the post or let go. Never destroyed: a
		 * ticket can retire during process teardown.
		 */
		struct SceneReturns
		{
			std::atomic<std::uint64_t> taken{ 0 }, returned{ 0 }, released{ 0 };
		};
		SceneReturns& Returns()
		{
			static auto* returns = new SceneReturns;
			return *returns;
		}
	}

	FrameTicket::~FrameTicket()
	{
		// The game half took the scene out of the post, and no render's Begin was handed it: the cadence skipped the snapshot, or a frame
		// on the main thread replaced it, which no superseded-ticket step carries. Nothing renders the ticket now. The scene builder makes
		// the next scene only once a Begin took this one, and a frame revision with DCLF's epochs waits for a fragment recorded for it, so
		// without this both would wait forever and DCLF would keep drawing the old scene. It goes back to the post for the next taker,
		// unless a Begin took a newer scene since or a newer one is posted.
		if (!scene || sceneHanded.exchange(true, std::memory_order_acq_rel))
			return;
		auto& returns = Returns();
		const bool returned = scene->serial > returns.taken.load(std::memory_order_acquire) &&
		                      RenderGraph::Frame::Revision::ReturnPostedFragment(s_sceneSource, std::move(*scene));
		(returned ? returns.returned : returns.released).fetch_add(1, std::memory_order_relaxed);
	}

	FrameDriver::TicketCounts FrameDriver::TakeTicketCounts()
	{
		auto& returns = Returns();
		return { ticketsMade.exchange(0), ticketsUnrendered.exchange(0), ticketsRemade.exchange(0), ticketsUnpaired.exchange(0), ticketScenesCarried.exchange(0),
			returns.returned.exchange(0), returns.released.exchange(0) };
	}

	// Scene/FrameView/FrameView.cpp. Whether DCLF's first claims are installed. Render thread.
	bool DrawsWorld();

	namespace
	{
		/**
		 * @brief Render thread, inside a revision's adoption point, after its versions. A resize points the engine's target views at new
		 * versions and keeps the views, so DCLF's imports of them still name the old images (the shadow mask every colour draw reads:
		 * black lighting, then garbage once the old memory is reused). Their imports are superseded, so every binding looks them up again.
		 */
		void FollowEngineTargetVersions()
		{
			namespace Vars = RenderGraph::Frame::Vars;
			namespace Targets = RenderGraph::Engine::Targets;
			static Targets::ShapeTable s_seen{};
			const auto table = Vars::Adopted(Vars::EngineTargetShapes());
			// A frame placement's layout replaces a target at the same shape, so each target's current texture counts too.
			static std::array<std::uint64_t, Targets::kColourSlots> s_colours{}, s_copies{};
			static std::array<std::uint64_t, Targets::kDepthSlots> s_depths{};
			const auto changed = [](std::uint64_t& a_seen, const Targets::TargetRef& a_ref) {
				const auto texture = Targets::Unbacked(a_ref) ? FrameAnchors::Texture() : Targets::Slot(a_ref);
				const auto current = texture ? texture.Current() : nullptr;
				const auto id = current ? current->GetGlobalResourceID() : 0;
				return std::exchange(a_seen, id) != id;
			};
			if (auto* renderer = CS_ENGINE_READ(Renderer, RecordTime, globals::game::renderer)) {
				auto& textures = DCLF::GpuTextures::Get();
				auto& colours = renderer->GetRuntimeData().renderTargets;
				for (std::size_t i = 0; i < std::size(colours) && i < table.colours.size(); ++i) {
					const bool shape = !(table.colours[i] == s_seen.colours[i]);
					const auto index = static_cast<std::uint32_t>(i);
					if (changed(s_colours[i], Targets::Colour(index)) || shape)
						textures.NoteViewChanged(REX::W32::AsReal(colours[i].SRV));
					if (changed(s_copies[i], Targets::ColourCopy(index)) || shape)
						textures.NoteViewChanged(REX::W32::AsReal(colours[i].SRVCopy));
				}
				auto& depths = renderer->GetDepthStencilData().depthStencils;
				for (std::size_t i = 0; i < std::size(depths) && i < table.depths.size(); ++i)
					if (changed(s_depths[i], Targets::Depth(static_cast<std::uint32_t>(i))) || !(table.depths[i] == s_seen.depths[i])) {
						textures.NoteViewChanged(REX::W32::AsReal(depths[i].depthSRV));
						textures.NoteViewChanged(REX::W32::AsReal(depths[i].stencilSRV));
					}
			}
			s_seen = table;
		}
	}

	void RegisterSceneSource()
	{
		namespace Revision = RenderGraph::Frame::Revision;
		Revision::FragmentSource source;
		source.name = "DCLF's scene";
		// The GPU traces sum an epoch under the feature its label names.
		const auto label = [](RenderGraphRuntime::Segment a_segment) -> std::pair<std::string, std::string> {
			using S = RenderGraphRuntime::Segment;
			switch (a_segment) {
			case S::ZPrepass:
				return { "CS DCLF: Z-prepass", "CS DCLF: Z-prepass inputs" };
			case S::MainOpaque:
				return { "CS DCLF: main opaque", "CS DCLF: main opaque inputs" };
			case S::ShadowView:
				return { "CS DCLF: shadow view", "CS DCLF: shadow view inputs" };
			case S::SkyOcclusion:
				return { "CS DCLF: Skylighting occlusion", "CS DCLF: Skylighting occlusion inputs" };
			case S::Reflection:
				return { "CS DCLF: reflection faces", "CS DCLF: reflection faces inputs" };
			case S::Forward:
				return { "CS DCLF: forward", "CS DCLF: forward inputs" };
			case S::FirstPersonDepth:
				return { "CS DCLF: first-person depth", "CS DCLF: first-person depth inputs" };
			case S::FirstPerson:
				return { "CS DCLF: first person", "CS DCLF: first-person inputs" };
			case S::WaterMask:
				return { "CS DCLF: water mask", "CS DCLF: water mask inputs" };
			case S::WaterSurface:
				return { "CS DCLF: water surface", "CS DCLF: water surface inputs" };
			case S::TerrainBake:
				return { "CS DCLF: terrain bake", "CS DCLF: terrain bake inputs" };
			default:
				return { "CS DCLF", "CS DCLF: inputs" };
			}
		};
		for (std::uint32_t segment = 0; segment < static_cast<std::uint32_t>(RenderGraphRuntime::Segment::Count); ++segment)
			if (IsDclfSegment(static_cast<RenderGraphRuntime::Segment>(segment))) {
				source.segments.push_back(segment);
				source.labels.push_back(label(static_cast<RenderGraphRuntime::Segment>(segment)));
			}
		source.taken = [](const std::shared_ptr<const void>& a_scene) {
			IndirectDraws::Get().SceneTaken(a_scene);
			auto& taken = Returns().taken;
			const std::uint64_t serial = IndirectDraws::SerialOf(a_scene);
			for (std::uint64_t seen = taken.load(std::memory_order_acquire); serial > seen && !taken.compare_exchange_weak(seen, serial, std::memory_order_acq_rel);) {
			}
		};
		source.adopt = [](const std::shared_ptr<const void>& a_scene) { IndirectDraws::Get().InstallScene(a_scene); };
		source.drop = [](const std::shared_ptr<const void>& a_scene, Revision::FragmentDrop a_why, std::string_view a_text, std::span<const std::uint32_t> a_epochs) {
			IndirectDraws::Get().DropScene(a_scene, a_why, a_text, a_epochs);
		};
		// Whether DCLF draws and a frame's coverage ran a DCLF epoch since the last Begin. A menu without a scene pass or a load screen
		// posts no scene, so a revision with DCLF's epochs adopts without one then, and DCLF stops (left).
		source.drawing = [] {
			const std::uint64_t runs = IndirectDraws::Get().SceneRecordedFrames();
			const bool ran = std::exchange(s_sceneRecordedSeen, runs) != runs;
			return ran && !Scene::FrameView::Get().NotDrawingYet();
		};
		// A revision left DCLF's scene on old versions. DCLF stops drawing here, at the adoption point, until its next scene covers a frame.
		source.left = [](std::uint64_t) {
			Scene::FrameView::Get().StopDrawing();
			FrameDriver::Get().NoteStoppedDrawing();
		};
		// What a Begin adopts of DCLF's scene. A routed render (native's render half) adopts exactly its ticket's fragment, at the ticket's
		// first render; a repeat adopts nothing. A loading screen's or movie's frame leaves the scene to a later Begin. Any other frame
		// (guest, native's frames that render on the producer) takes the newest posted one, and its game half installs what was adopted.
		source.take = [](std::optional<Revision::Fragment>& a_given) { return FrameDriver::Get().TakeAtBegin(a_given); };
		// A scene is the world's whose work was taken in it. One of an ended world is passed over: counted as taken, so the builder
		// makes its next scene, and let go through the frame lane.
		source.current = [](std::uint64_t a_stamp) { return ::Snapshot::Holders::Current(a_stamp); };
		source.stale = &StaleScene;
		// The graph conditions for the adopted variables, after the adoption point's revision work.
		source.afterAdoption = [] {
			TracyCZoneN(afterScene, "CS.DCLF.AfterSceneStep", true);
			FrameDriver::Get().NoteAdopted(IndirectDraws::Get().AdoptedPublication());
			IndirectDraws::Get().AfterSceneStep();
			// The game half's family decisions read the revision adopted here.
			IndirectDraws::Get().PublishFamilyRenderState();
			TracyCZoneEnd(afterScene);
		};
		// Native mode with segments: the build point at Renderer::Begin, before the frame's schedule is chosen. BeginFrame then skips it.
		source.frameStart = [](std::uint64_t a_frame) {
			IndirectDraws::Get().BuildPoint();
			s_buildPointFrame = a_frame;
		};
		source.drawsWorld = [] { return DrawsWorld(); };
		s_sceneSource = Revision::RegisterFragmentSource(std::move(source));
		Revision::OnVersionsAdopted([] { FollowEngineTargetVersions(); });
	}

	namespace
	{
		std::array<TicketPartCapture, kTicketParts> s_ticketParts{};  // install
		std::array<TicketPartFold, kTicketParts> s_ticketPartFolds{};  // install
	}

	void RegisterTicketPart(TicketPart a_part, TicketPartCapture a_capture, TicketPartFold a_fold)
	{
		s_ticketParts[static_cast<std::size_t>(a_part)] = a_capture;
		s_ticketPartFolds[static_cast<std::size_t>(a_part)] = a_fold;
	}

	const void* TicketPartOf(TicketPart a_part)
	{
		const auto* ticket = FrameDriver::Get().Ticket();
		return ticket ? ticket->parts[static_cast<std::size_t>(a_part)].get() : nullptr;
	}

	std::shared_ptr<const void> TicketPartHeld(TicketPart a_part)
	{
		const auto* ticket = FrameDriver::Get().Ticket();
		return ticket ? ticket->parts[static_cast<std::size_t>(a_part)] : nullptr;
	}

	bool TicketUtilityShader()
	{
		const auto* ticket = FrameDriver::Get().Ticket();
		return ticket && ticket->utilityShader;
	}

	RenderGraph::Frame::Revision::FragmentSourceId SceneSource()
	{
		return s_sceneSource;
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
		/** @brief The sequence of the publication the frame revision adopted last, 0 for none. Render owner. */
		std::uint64_t AdoptedSequence()
		{
			const auto adopted = std::static_pointer_cast<const ScenePublication>(IndirectDraws::Get().AdoptedPublication());
			return adopted ? adopted->sequence : 0;
		}
	}

	RenderGraph::Frame::Revision::FragmentTake FrameDriver::TakeAtBegin(std::optional<RenderGraph::Frame::Revision::Fragment>& a_given)
	{
		using Take = RenderGraph::Frame::Revision::FragmentTake;
		if (expected) {
			// The ticket's scene goes to the revision once; a repeat of the ticket takes nothing.
			if (!expected->sceneHanded.exchange(true, std::memory_order_acq_rel))
				a_given = std::exchange(expected->scene, std::nullopt);
			return Take::Given;
		}
		const auto& snapshot = Snapshot::Current();
		if (snapshot && (snapshot->kind == Snapshot::FrameKind::Loading || snapshot->kind == Snapshot::FrameKind::Movie))
			return Take::Skip;
		// Out of the world a scene posted before it ended would bring the old world back. The next world update's ticket takes it.
		if (OutOfWorld())
			return Take::Skip;
		// A repeated render keeps the scene its ticket installed.
		if (RepeatsTicket())
			return Take::Given;
		return Take::Newest;
	}

	bool FrameDriver::RepeatsTicket() const
	{
		return ticket && Snapshot::Render().repeat && ticket->snapshot == Snapshot::CurrentId();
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
		// The posts below wake the coordinator once, when this scope ends.
		ScenePassWakeBatch wakes;
		// Both halves at the frame start point, after the frame's Begin (guest, and native's frames on one thread). A repeated
		// render of a snapshot renders its ticket again: the scene source took no new scene at its Begin, so the publication stays the
		// ticket's. A frame revision adopted with a held scene can still bring a newer one: the ticket is made again.
		const bool repeat = RepeatsTicket();
		if (!repeat || AdoptedSequence() > ticket->publication) {
			if (repeat)
				ticketsRemade.fetch_add(1, std::memory_order_relaxed);
			MakeTicket(Snapshot::LastGameId(), false);
			RenderTicket(gameTicket);
		}
		// Native: the rest of the driver's game half reads the update's globals, not the render side's adopted ones.
		if (Scene::FrameView::InGameHalf())
			FrameGlobals::BeginGameHalf(ticket->globals);
		BeginFrame();
	}

	void FrameDriver::SceneGameStart()
	{
		const StallProbe::SlowScope slow("dclf: game start", nullptr, kPartUs);
		ScenePassWakeBatch wakes;
		MakeTicket(Snapshot::LastGameId(), true);
		// The rest of the driver's game half reads the update's globals, not the render side's adopted ones.
		if (Scene::FrameView::InGameHalf())
			FrameGlobals::BeginGameHalf(gameTicket->globals);
	}

	void FrameDriver::TicketSuperseded(const FrameTicket& a_old, const FrameTicket& a_fresh)
	{
		// The parts every update adds to carry the old ticket's updates, which no render will see otherwise.
		for (std::size_t part = 0; part < kTicketParts; ++part)
			if (const auto fold = s_ticketPartFolds[part])
				a_fresh.parts[part] = fold(a_old.parts[part], a_fresh.parts[part]);
		// Neither ticket reached a render yet: the game thread owns both scenes until the publish. A revision may wait for exactly the
		// old one's fragment, so the fresh ticket takes it when it brought none; a fresh one supersedes it.
		if (a_old.sceneHanded.exchange(true, std::memory_order_acq_rel) || !a_old.scene)
			return;
		if (!a_fresh.scene) {
			a_fresh.scene = std::exchange(a_old.scene, std::nullopt);
			ticketScenesCarried.fetch_add(1, std::memory_order_relaxed);
		}
	}

	void FrameDriver::ExpectTicket(std::shared_ptr<const FrameTicket> a_ticket)
	{
		expected = std::move(a_ticket);
	}

	void FrameDriver::SceneRenderStart()
	{
		if (!expected)
			::RenderGraph::Fatal("Drawcall Limit Fix", "a routed render's frame start without its ticket");
		RenderTicket(std::exchange(expected, nullptr));
		BeginFrame();
	}

	void FrameDriver::RenderTicket(std::shared_ptr<const FrameTicket> a_ticket)
	{
		if (ticket == a_ticket)
			return;
		// The render side's reference retires through the frame lane: it may be the ticket's last (its installed frame may hold a
		// publication's last reference).
		if (ticket)
			Snapshot::Retire::AfterThisFrame(Snapshot::Retire::Lane::Frame, std::move(ticket));
		ticket = std::move(a_ticket);
	}

	void FrameDriver::UnrenderedUpdate(std::uint64_t a_snapshot)
	{
		ScenePassWakeBatch wakes;
		MakeTicket(a_snapshot, false);
	}

	void FrameDriver::MakeTicket(std::uint64_t a_snapshot, bool a_takeScene)
	{
		::Snapshot::Holders::Begin(::Snapshot::Holders::Scope::World);
		auto previous = std::move(gameTicket);
		{
			const StallProbe::SlowScope slow("dclf: ticket", nullptr, kPartUs);
			gameTicket = GameFrameStart(a_snapshot, a_takeScene);
		}
		ticketsMade.fetch_add(1, std::memory_order_relaxed);
		if (!previous)
			return;
		// It may hold a publication's last reference, so it goes to the frame lane, after the newest frame that may have rendered it. A
		// ticket no render took retires unused; its sampling job ran all the same.
		if (!previous->rendered.load(std::memory_order_acquire))
			ticketsUnrendered.fetch_add(1, std::memory_order_relaxed);
		Snapshot::Retire::AfterThisFrame(Snapshot::Retire::Lane::Frame, std::move(previous));
	}

	std::shared_ptr<const FrameTicket> FrameDriver::GameFrameStart(std::uint64_t a_snapshot, bool a_takeScene)
	{
		// The game half reads and writes the engine once per game update: its reads are the update's capture.
		const Snapshot::EngineReads::CaptureScope capture;
		auto t = std::make_shared<FrameTicket>();
		t->snapshot = a_snapshot;
		// Start a load's hold before anything checks whether a load screen is up.
		LoadHold::OnFrameStart();
		LoadedCapture::Update();
		AlwaysRender::Update();
		DCLF::Diagnostics::Notify(DCLF::Diagnostics::FrameBegin{});
		auto& scene = Scene::Coordinator::Get();
		auto& view = Scene::FrameView::Get();
		auto& draws = IndirectDraws::Get();
		// The update's copy group collects the game half's engine reads from here. They run from the render-safe barrier to the seal.
		Snapshot::CopyGroup::Open();
		scene.SetScenePassMode(true);
		// A classify input change drops every classification, because they follow the objects' events, not the inputs.
		static Extensions::ClassifyInputSet inputsSeen = Extensions::SampleClassifyInputs();
		if (const auto inputs = Extensions::SampleClassifyInputs(); inputs != std::exchange(inputsSeen, inputs))
			view.RequestVerdictsInvalidated();
		ScopedPerfEvent event("CS DCLF: scene tables");
		{
			DCLF_ZONE("CS.DCLF.BF.ViewBeginFrame");
			const StallProbe::SlowScope slow("dclf: view begin frame", nullptr, kPartUs);
			RenderThreadBudget::Part captures(RenderThreadBudget::Bucket::SceneCaptures);
			view.BeginFrame();
		}
		t->globals = view.FrameGlobalsOfFrame();
		t->sceneStep = view.SceneStep();
		// The game half's readers see the update's globals.
		const FrameGlobals::Scope globals(t->globals);
		TracyCZoneN(bfCamera, "CS.DCLF.BF.Camera", true);
		CameraCuts::NoteUpdate();
		Extensions::PaletteRowsFrameStart();
		TracyCZoneEnd(bfCamera);
		// Load screen frames have no claims, so they are never waited for or required to be covered.
		t->loading = Scene::FrameView::IsLoadingScreenUp();
		t->utilityShader = CS_ENGINE_READ(Shaders, CapturePoint, globals::game::utilityShader) != nullptr;
		{
			// The publication the frame revision adopted at this frame's Begin, with the staged builds it was recorded on.
			// Nothing waits here: a newer snapshot not ready yet leaves the adopted one, recorded on the graphs that run.
			// A routed update runs before its render's Begin: it takes the newest posted fragment into the ticket, whose render adopts it,
			// and installs its publication (none new: the publication the render side adopted last).
			DCLF_ZONE("CS.DCLF.BF.Adopt");
			const StallProbe::SlowScope slow("dclf: hand over", nullptr, kPartUs);
			RenderThreadBudget::Part exchange(RenderThreadBudget::Bucket::Exchange);
			std::shared_ptr<const void> publication;
			if (a_takeScene) {
				t->scene = RenderGraph::Frame::Revision::TakePostedFragment(s_sceneSource);
				publication = t->scene ? draws.PublicationOf(t->scene->value) : renderAdopted.Load();
			} else
				publication = draws.AdoptedPublication();
			view.HandOverAtFrameStart(publication);
		}
		t->publication = view.InstalledSequence();
		// The views' game work: what they read of the engine, for the render half's view start (a ticket part).
		{
			const StallProbe::SlowScope slow("dclf: view work", nullptr, kPartUs);
			RunViewWork(Api::ViewPoint::FrameStartGame);
		}
		{
			DCLF_ZONE("CS.DCLF.BF.Claims");
			const StallProbe::SlowScope slow("dclf: claims", nullptr, kPartUs);
			// While DCLF draws, the installed publication's claims install. The first installation, and the first after a stop, waits for a
			// render whose coverage of DCLF's claims epochs passed, after the last stop: until then nothing of DCLF's scene draws. The render
			// half checks coverage.
			RenderThreadBudget::Part exchange(RenderThreadBudget::Bucket::Exchange);
			if (view.HasInstalled() && (!view.NotDrawingYet() || coveredLast.load(std::memory_order_acquire) == view.StopsApplied() + 1))
				view.InstallClaims();
			DCLF::Diagnostics::Notify(DCLF::Diagnostics::GateReleasesReport{ view.SceneStep() });
			// Release the LOD gates the installed publications flipped.
			Extensions::ComponentsAdopt(view.SceneStep(), view.AdoptedClaims(), view.AdoptedDeltas());
			view.ClearAdoptedDeltas();
		}
		// Serve what the coordinator asked of the frame start, outside load screens. Switch catch-ups write engine memory, so they go before the culls.
		{
			const auto eventsStart = std::chrono::steady_clock::now();
			const StallProbe::SlowScope slow("dclf: frame requests", nullptr, kPartUs);
			if (!view.NoteLoadingScreen(t->loading))
				view.ServeFrameRequests();
			counters.timing.eventsMs += MillisecondsSince(eventsStart);
		}
		TracyCZoneN(bfFamilies, "CS.DCLF.BF.SourcesAndFamilies", true);
		{
			DCLF_ZONE("CS.DCLF.BF.ShadowSourcesFrameStart");
			const StallProbe::SlowScope slow("dclf: shadow sources", nullptr, kPartUs);
			Extensions::ShadowSourcesFrameStart(view.SceneStep());
		}
		// Draw families decide before the frame values' inputs are taken.
		{
			DCLF_ZONE("CS.DCLF.BF.DecideDrawFamilies");
			const StallProbe::SlowScope slow("dclf: draw families", nullptr, kPartUs);
			draws.DecideDrawFamilies(view.SceneStep());
		}
		TracyCZoneEnd(bfFamilies);
		{
			DCLF_ZONE("CS.DCLF.BF.TakeFrameValueInputs");
			const StallProbe::SlowScope slow("dclf: frame value inputs", nullptr, kPartUs);
			// The capture reads the shading changes the take empties.
			std::vector<Api::ShadingFieldValue> fields;
			{
				const StallProbe::SlowScope slowPart("dclf: shading fields", nullptr, kPartUs);
				fields = Extensions::CaptureShadingFields(view);
			}
			{
				const StallProbe::SlowScope slowPart("dclf: late poses", nullptr, kPartUs);
				t->latePlan = LatePoses::PrepareFrame();
			}
			auto plans = view.TakePlacementPlans();
			auto shading = view.TakeShadingItems();
			FrameValues::CaptureDeriveNodes(shading);
			// First person's rows and palettes must be taken before Main::Draw moves the skeleton into its root's space. Sampled whether
			// or not this frame's render covers the root views: a render that draws them must find them.
			bool rootViews = false;
			for (std::uint32_t i = 0; i < Extensions::Views().rootCount; ++i)
				rootViews = rootViews || Extensions::ViewRegistered(Extensions::Views().rootViews[i]);
			const auto claims = rootViews ? view.FrameClaims() : nullptr;
			std::shared_ptr<FrameValues::RootViews> samples;
			{
				const StallProbe::SlowScope slowPart("dclf: root views", nullptr, kPartUs);
				samples = FrameValues::Get().TakeRootViews(plans, claims.get());
			}
			// The ticket's sampling job, rendered or not. Every render's upload job comes after it on the frame values' chain.
			const StallProbe::SlowScope slowKick("dclf: kick sample", nullptr, kPartUs);
			t->valuesSample = FrameValues::Get().KickSample(std::move(plans), std::move(shading), std::move(fields), t->globals, std::move(samples));
		}
		// Native's game half: what it installed, for its renders.
		if (Scene::FrameView::InGameHalf()) {
			const StallProbe::SlowScope slow("dclf: installed frame", nullptr, kPartUs);
			t->installed = view.TakeInstalledFrame();
			std::scoped_lock lock(recentTicketsMutex);
			recentTickets[recentTicketNext++ % recentTickets.size()] = t;
		}
		// The features' values the render half reads instead of the engine.
		for (std::size_t part = 0; part < kTicketParts; ++part)
			if (const auto take = s_ticketParts[part]) {
				DCLF_ZONE("CS.DCLF.BF.TicketParts");
				const StallProbe::SlowScope slow("dclf: ticket part", nullptr, kPartUs);
				t->parts[part] = take();
			}
		return t;
	}

	void FrameDriver::BeginFrame()
	{
		// The render half reads the ticket, the snapshot and CS's frame. The live-read detector counts any engine read here.
		const Snapshot::EngineReads::FrameStartScope frameStartReads;
		const auto& t = *ticket;
		const bool first = !t.rendered.exchange(true, std::memory_order_acq_rel);
		// The render draws DCLF's work only when the frame revision adopted the publication the ticket installed. A routed render whose
		// ticket's fragment was held for a revision still in preparation, or dropped, draws none.
		const bool paired = AdoptedSequence() == t.publication;
		if (!paired)
			ticketsUnpaired.fetch_add(1, std::memory_order_relaxed);
		occlusionWanted = occlusionDrawn = occlusionTaken = occlusionAsked = 0;
		// An extension added or removed last frame is built here, before anything decides what the frame's recordings cover.
		// In native mode with segments this already ran at Renderer::Begin, and no build may attach after that.
		if (s_buildPointFrame != RenderGraph::Frame::Driver::Current().frame)
			IndirectDraws::Get().BuildPoint();
		auto& view = Scene::FrameView::Get();
		auto& draws = IndirectDraws::Get();
		// Each render has its own scene step: the epochs' once-a-frame guards and commits are keyed by it.
		view.StepRender(t.sceneStep, first);
		// Native: the render side reads what its ticket's game half installed, not what a newer game half installs meanwhile.
		view.AdoptInstalledFrame(t.installed);
		FrameGlobals::Adopt(t.globals);
		{
			DCLF_ZONE("CS.DCLF.BF.SyncFrameTables");
			view.SyncFrameTables();
		}
		draws.PostLookupInputs();
		// Native: the draw families' mirrors are drained on the render side, whose commits read them (on one thread, the game half drained them).
		if (t.installed) {
			DCLF_ZONE("CS.DCLF.BF.ServeDrawFamilies");
			Extensions::ServeDrawFamilies(view.SceneStep());
		}
		// Views start before the coverage, which decides whether their members are drawn.
		RunViewWork(Api::ViewPoint::FrameStartBeforeCoverage);
		{
			DCLF_ZONE("CS.DCLF.BF.Coverage");
			// DCLF draws nothing before its first covered frame, or after an adoption stopped it. While it draws, an uncovered frame is
			// a tap error, because the adopted snapshot stays current until a Begin adopts a newer one with its builds. Load screen frames draw no world (EngineState::LoadScreen).
			RenderThreadBudget::Part exchange(RenderThreadBudget::Bucket::Exchange);
			const bool covered = draws.DecideCoverage();
			coveredLast.store(covered ? view.StopsAsked() + 1 : 0, std::memory_order_release);
			if (!(covered && view.HasInstalled()) && !view.NotDrawingYet() && !t.loading && paired) {
				// The graph itself stopped, so no snapshot can cover a frame again and that reason is the defect.
				// "GPU completion timeline failed" means a timeline read UINT64_MAX, which Windows sets on a removed device's fences.
				// A lost device ends the game here with its reason logged. A fatal message box would hide behind the full-screen window.
				const HRESULT removed = globals::d3d::device ? globals::d3d::device->GetDeviceRemovedReason() : S_OK;
				if (removed != S_OK || Testing::DeviceLossSeen()) {
					const auto reason = fmt::format("Drawcall Limit Fix: the GPU device was lost (D3D11's removed reason {:#x}, BasicRHI saw it {}) before frame {}; "
													"the game ends. The GPU work it was running is in the log above (crash markers with DXVK_DEBUG=hang, or the hang "
													"report's stream order)",
						static_cast<std::uint32_t>(removed), Testing::DeviceLossSeen(), view.SceneStep());
					logger::critical("{}", reason);
					Testing::ReportDeviceLost("D3D11 device removed at DCLF's frame start", 0, "", "");
					spdlog::default_logger()->flush();
					::TerminateProcess(::GetCurrentProcess(), 0xDEAD0007u);
				}
				if (auto& runtime = RenderGraphRuntime::Get(); !runtime.IsActive())
					::RenderGraph::Fatal("Drawcall Limit Fix", fmt::format("the render graph stopped before frame {} ({}), and DCLF draws only through it once it "
													 "draws. D3D11's device removed reason: {:#x}",
						view.SceneStep(), runtime.GetDisabledReason(), static_cast<std::uint32_t>(globals::d3d::device->GetDeviceRemovedReason())));
				RenderGraph::Frame::Driver::NoteTapError(RenderGraph::Frame::Driver::TapError::Uncovered, RenderGraph::Frame::SegmentId::Count,
					fmt::format("DCLF: frame {} is not covered by the scene it adopted at its Begin: {}", view.SceneStep(), draws.CoverageState()));
			}
		}
		TracyCZoneN(bfKicks, "CS.DCLF.BF.AheadAndKicks", true);
		{
			DCLF_ZONE("CS.DCLF.BF.PostAheadContext");
			draws.PostAheadContext();
		}
		// Tasks on DCLF's executor that are never joined.
		{
			DCLF_ZONE("CS.DCLF.BF.RootStatesKick");
			Extensions::RootStatesKick();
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
			// Producers' uploads may only wait for CPU frames signalled before the last present.
			::RenderGraph::Frame::Retirement::SealCpuFrames();
			FrameValues::Get().SetLatePoses(t.latePlan);
			// The render's upload of what the ticket's sampling job (and any before it) staged. A repeated render uploads again.
			(void)FrameValues::Get().Kick(t.globals, t.valuesSample);
		}
		{
			DCLF_ZONE("CS.DCLF.BF.MakeFramePayload");
			(void)draws.MakeFramePayload();
		}
	}

	void FrameDriver::DepthCommitted()
	{
		Extensions::TriggerScope trigger(Draws::CoreTriggerOf(Draws::CoreTrigger::DepthCommitted));
		// Late poses are parts a plugin hid after the shadow maps. Confirm them before the depth epoch, so later epochs read the late copies.
		// Native confirmed them at the end of its game half, into the ticket; only the ticket's first depth pass uses them. Guest's shadow
		// maps ran just before on this thread, so it looks for what the plugin hid there.
		const bool nativeLate = ticket && ticket->latePosesConfirmed && std::exchange(latePosesStep, ticket->sceneStep) != ticket->sceneStep;
		if (RenderGraph::Engine::Native::Active() ? nativeLate : LatePoses::ConfirmFrame())
			FrameValues::Get().UseLatePoses();
		// The depth epoch hosts the view passes, such as reflection faces and first-person depth, so they draw after its index pool copies.
		// Drawn against the previous frame's pool, a reused slot would read old indices with new vertices and fault the device.
		// A frame whose depth epoch did not commit runs the view work after, with stale inputs, and draws nothing.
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

	void FrameDriver::BeforePresent()
	{
		// Queue the frame signal before the present. EndFrame runs after the present and would ride the next frame's command list.
		Direct::QueueFrameSignal();
	}

	void FrameDriver::GameHalfStart()
	{
		Scene::FrameView::SetGameHalf(true);
	}

	void FrameDriver::GameHalfEnd()
	{
		const Snapshot::EngineReads::CaptureScope capture;
		// Guest confirms at its depth pass (DepthCommitted).
		if (RenderGraph::Engine::Native::Active()) {
			const bool confirmed = LatePoses::ConfirmFrame();
			if (gameTicket)
				gameTicket->latePosesConfirmed = confirmed;
		}
		Scene::FrameView::SetGameHalf(false);
		FrameGlobals::EndGameHalf();
	}

	void FrameDriver::UpdateEnd()
	{
		const Snapshot::EngineReads::CaptureScope capture;
		LatePoses::CheckAtUpdateEnd();
	}

	void FrameDriver::PassOver(RenderGraph::Frame::Revision::Fragment&& a_fragment)
	{
		const std::uint64_t serial = IndirectDraws::SerialOf(a_fragment.value);
		IndirectDraws::Get().ScenePassedOver(a_fragment.value);
		auto& taken = Returns().taken;
		for (std::uint64_t seen = taken.load(std::memory_order_acquire); serial > seen && !taken.compare_exchange_weak(seen, serial, std::memory_order_acq_rel);) {
		}
		Snapshot::Retire::AfterThisFrame(Snapshot::Retire::Lane::Frame, std::make_shared<RenderGraph::Frame::Revision::Fragment>(std::move(a_fragment)));
	}

	void FrameDriver::LeaveWorld()
	{
		if (::Snapshot::Holders::End(::Snapshot::Holders::Scope::World))
			logger::info("[DCLF] the world ended: DCLF lets go of its last world scene");
	}

	bool FrameDriver::OutOfWorld()
	{
		return ::Snapshot::Holders::Left(::Snapshot::Holders::Scope::World);
	}

	namespace
	{
		/**
		 * @brief Counts the scene of an ended world's ticket as taken, unless a render's Begin or a newer ticket got it first. The scene
		 * left the post when the game half took it, so no later take sees it, and the snapshot builder starts nothing new until the last
		 * scene it posted was taken.
		 */
		void PassOverSceneOf(const FrameTicket& a_ticket)
		{
			if (!a_ticket.sceneHanded.exchange(true, std::memory_order_acq_rel) && a_ticket.scene)
				FrameDriver::Get().PassOver(*std::exchange(a_ticket.scene, std::nullopt));
		}
	}

	void FrameDriver::EndGameTickets()
	{
		auto& driver = Get();
		// No world frame renders this ticket now, so its scene is passed over rather than put back on the post.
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
		// The world's stamp ended, so the take hands the posted scene to the stale path.
		(void)RenderGraph::Frame::Revision::TakePostedFragment(s_sceneSource);
	}

	namespace
	{
		/** @brief Render side, once the world ended. What a ticket keeps of the world: its installed frame and its scene fragment. */
		void DropWorldOf(const FrameTicket& a_ticket)
		{
			PassOverSceneOf(a_ticket);
			if (a_ticket.installed)
				Snapshot::Retire::AfterThisFrame(Snapshot::Retire::Lane::Frame, std::move(a_ticket.installed));
			// One a newer ticket's scene replaced: that one counts for it.
			if (a_ticket.scene) {
				Snapshot::Retire::AfterThisFrame(Snapshot::Retire::Lane::Frame, std::make_shared<RenderGraph::Frame::Revision::Fragment>(std::move(*a_ticket.scene)));
				a_ticket.scene.reset();
			}
		}
	}

	void FrameDriver::EndRenderTickets()
	{
		auto& driver = Get();
		// No render reads these tickets again before a new world's, so what they installed goes now, through the frame lane like the
		// tickets themselves.
		{
			// Snapshots a parked render thread still holds keep the world's last few tickets.
			std::scoped_lock lock(driver.recentTicketsMutex);
			for (auto& left : driver.leftTickets)
				if (const auto held = std::exchange(left, {}).lock())
					DropWorldOf(*held);
		}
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
		// The newest cull frame keeps its view batches, and through them the scene's draws and tables.
		if (auto cull = Direct::LatestCullFrame()) {
			Direct::DropCullFrame();
			Snapshot::Retire::AfterThisFrame(Snapshot::Retire::Lane::Frame, std::move(cull));
		}
		// The frame values keep the last view batches until a producer replaces them, and an armed CPU frame that was never taken keeps
		// its own. Both would keep the draws and tables through the menu.
		FrameValues::Get().SetViewBatches(nullptr);
		Direct::KickCpuFrameState(nullptr);
	}

	void FrameDriver::EndWakeScene()
	{
		// The publications let go above return the coordinator's retired leases and engine references as the frame lane drops them, which
		// is after everything pushed before it, so the scene lane takes them in the pass this wakes.
		struct WakeScene
		{
			~WakeScene() { Scene::Coordinator::Get().WakeLeftWorld(); }
		};
		Snapshot::Retire::AfterThisFrame(Snapshot::Retire::Lane::Frame, std::make_shared<const WakeScene>());
	}

	void FrameDriver::EndFrame()
	{
		// The world ended. Let go once a frame that draws no world ends, since a world frame still running may read the scene.
		if (::Snapshot::Holders::EndsDue(::Snapshot::Holders::Scope::World, ::Snapshot::Holders::Side::Render)) {
			const auto kind = RenderGraph::Frame::Driver::Current().kind;
			if (kind != RenderGraph::Frame::Kind::World && kind != RenderGraph::Frame::Kind::FrozenWorld)
				::Snapshot::Holders::RunEnds(::Snapshot::Holders::Scope::World, ::Snapshot::Holders::Side::Render);
		}
		LoadHold::OnFrameEnd();
		const auto start = std::chrono::steady_clock::now();
		// End the CPU pipeline's frame first, so the retirement points bound below cover it.
		Direct::EndFrame();
		TracyCZoneN(efBind, "CS.DCLF.EF.BindAdoptedAndValues", true);
		// Keep what the frame read from reuse until its GPU work retires.
		IndirectDraws::Get().BindAdopted();
		FrameValues::Get().EndFrame();
		FrameData::EndFrame();
		TracyCZoneEnd(efBind);
		TracyCZoneN(efReports, "CS.DCLF.EF.Reports", true);
		// Once per frame number. Menus and loads hold the number still while Presents continue.
		static std::uint32_t reportedFrame = ~0u;
		if (const std::uint32_t frame = Scene::FrameView::Get().SceneStep(); std::exchange(reportedFrame, frame) != frame)
			DCLF::Diagnostics::Notify(DCLF::Diagnostics::RenderThreadReport{ frame });
		// Native's render thread leaves the load screen note to the game half (each ticket's), which owns the scene pass's load state
		// and the switch events' thread.
		if (!RenderGraph::Engine::Native::RenderThread::OnRenderThread())
			Scene::FrameView::Get().NoteLoadingScreen(Scene::FrameView::LoadingScreenInFrame());
		TracyCZoneEnd(efReports);
		counters.timing.eventsMs += MillisecondsSince(start);
	}

	void FrameDriver::ShadowCastersSelected()
	{
		Draws::ListShadowViews();
	}

	void FrameDriver::BeforeShadowMaps()
	{
		ScopedPerfEvent event("CS DCLF: shadow views");
		const auto start = std::chrono::steady_clock::now();
		Draws::NoteShadowRevisionInputs();
		if (const auto* epochs = Extensions::ShadowEpochs())
			epochs->beforeShadowMaps();
		const double ms = MillisecondsSince(start);
		counters.timing.sceneMs += ms;
		counters.timing.sceneMaxMs = std::max(counters.timing.sceneMaxMs, ms);
	}

	void FrameDriver::AfterShadowMaps()
	{
		// One epoch draws the shadow views and the occlusion maps taken before the shadow maps.
		const std::uint32_t wanted = std::exchange(occlusionWanted, 0u);
		occlusionTaken = wanted;
		const auto* epochs = Extensions::ShadowEpochs();
		occlusionDrawn = epochs ? epochs->afterShadowMaps(wanted) : 0u;
	}

	void FrameDriver::EarlyPrepass()
	{
		// Runs after the registration jobs finish. Reads none of the coordinator's state.
		ScopedPerfEvent event("CS DCLF: accumulator tables and pipelines");
		const auto start = std::chrono::steady_clock::now();
		auto& view = Scene::FrameView::Get();
		view.PostAccumulateInputs();
		const double ms = MillisecondsSince(start);
		counters.timing.buildMs += ms;
		counters.timing.buildMaxMs = std::max(counters.timing.buildMaxMs, ms);
		++counters.timing.frames;
	}

	void FrameDriver::Prepass()
	{
		auto& view = Scene::FrameView::Get();
		// The only point in the frame where `currentAccumulator` is the main camera's, so latch it for the frame.
		view.LatchAccumulator();
		// The main camera's shadow state is current here.
		view.RefreshFrameConstants();
	}

	bool FrameDriver::OcclusionReady(std::uint32_t a_map)
	{
		if (a_map >= Extensions::kOcclusionMaps || !Extensions::OcclusionOn(a_map))
			return false;
		occlusionAsked |= 1u << a_map;
		const std::uint8_t phase = Extensions::OcclusionMapOf(a_map).phase;
		auto& view = Scene::FrameView::Get();
		const auto set = view.FrameClaims();
		std::string_view missing;
		bool ready = false;
		if (const auto* epochs = Extensions::ShadowEpochs(); !set || !(set->drawn & phase))
			missing = "the frame's set does not draw its occluders";
		else if (epochs)
			ready = epochs->occlusionReady(a_map, missing);
		if (!missing.empty())
			LoadHold::NoteUndrawable(LoadHold::View::Occlusion, fmt::format("occlusion map {} cannot be drawn: {}", a_map, missing));
		// Occluders still joining the map's phase are left out until they join.
		occlusionFrames.joining[a_map] += ready && view.SetLacking(phase) > 0 ? 1 : 0;
		occlusionWanted |= ready ? 1u << a_map : 0u;
		return ready;
	}

	bool FrameDriver::OcclusionDrawn(std::uint32_t a_map)
	{
		if (a_map >= Extensions::kOcclusionMaps || !Extensions::OcclusionOn(a_map))
			return false;
		const std::uint32_t bit = 1u << a_map;
		if (occlusionDrawn & bit)
			return true;
		++occlusionFrames.empty[a_map];
		// OcclusionReady named what a map it did not take lacks.
		const bool taken = occlusionTaken & bit;
		if (taken || !(occlusionAsked & bit))
			LoadHold::NoteUndrawable(LoadHold::View::Occlusion,
				fmt::format("occlusion map {} was {}", a_map, taken ? "taken for the shadow epoch, which did not draw it" : "not set up at the shadow maps"));
		return false;
	}

	FrameDriver::OcclusionFrames FrameDriver::TakeOcclusionFrames()
	{
		auto frames = std::exchange(occlusionFrames, OcclusionFrames{});
		for (std::uint32_t map = 0; map < Extensions::kOcclusionMaps; ++map)
			frames.lacking[map] = Scene::FrameView::Get().SetLacking(Extensions::OcclusionMapOf(map).phase);
		return frames;
	}

	void FrameDriver::BeforeOpaquePass()
	{
		if (const auto* view = Extensions::PrimaryView())
			view->beforeOpaque();
	}

	void FrameDriver::AfterOpaquePass()
	{
		if (const auto* view = Extensions::PrimaryView())
			view->afterOpaque();
	}
}

namespace SceneRenderer
{
	bool FrameDriver::RegisterHolders()
	{
		namespace H = ::Snapshot::Holders;
		H::Register({ .name = "DCLF.FrameTickets", .bound = H::Bound::World, .side = H::Side::Any,
			.count = [] { return H::Count{ .items = H::Live<FrameTicket>::Alive() }; }, .holds = "a frame ticket: its installed frame, scene and late-pose plan",
			.end = &EndRenderTickets, .endSide = H::Side::Render, .order = H::EndOrder::RenderTickets });
		H::Register({ .name = "DCLF.FrameDriver.GameTicket", .bound = H::Bound::World, .side = H::Side::Game,
			.count = [] { return H::Count{ .items = Get().gameTicket ? 1u : 0u }; }, .holds = "the game side's newest ticket", .end = &EndGameTickets,
			.order = H::EndOrder::GameTickets });
		H::Register({ .name = "DCLF.FrameDriver.RenderTickets", .bound = H::Bound::World, .side = H::Side::Render,
			.count = [] { return H::Count{ .items = (Get().ticket ? 1u : 0u) + (Get().expected ? 1u : 0u) }; },
			.holds = "the render side's ticket and the routed render's expected one", .end = &EndRenderTickets, .endSide = H::Side::Render,
			.order = H::EndOrder::RenderTickets });
		H::Register({ .name = "DCLF.SceneFragment", .bound = H::Bound::World, .side = H::Side::Any,
			.count = [] { return H::Count{ .items = RenderGraph::Frame::Revision::FragmentPosted(s_sceneSource) ? 1u : 0u }; },
			.holds = "a posted scene snapshot and its publication, not taken", .end = &EndSceneFragment, .order = H::EndOrder::SceneFragment });
		H::Register({ .name = "DCLF.ScenePublication", .bound = H::Bound::World, .side = H::Side::Any,
			.count = [] { return H::Count{ .items = H::Live<ScenePublication>::Alive() }; },
			.holds = "a scene publication: tables, lookups, claims, catalog and its retirement hold", .end = &EndWakeScene, .endSide = H::Side::Render,
			.order = H::EndOrder::WakeScene });
		return true;
	}

	namespace
	{
		[[maybe_unused]] const bool g_frameDriverHolders = FrameDriver::RegisterHolders();
	}
}
