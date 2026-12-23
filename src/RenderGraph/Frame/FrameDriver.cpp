#include "RenderGraph/Frame/FrameDriver.h"
#include "Render/Runtime/LateRecordingThread.h"

#include "Features/Upscaling.h"
#include "Globals.h"
#include "StallProbe.h"
#include "State.h"

#include "RenderGraph/Async/Lanes.h"
#include "RenderGraph/BuildManager.h"
#include "EnginePorts/Bink/Bink.h"
#include "EnginePorts/ImageSpace/ImageSpace.h"
#include "EnginePorts/LoadingScreen/LoadingScreen.h"
#include "RenderGraph/Native/Native.h"
#include "RenderGraph/Native/RenderThread.h"
#include "EnginePorts/Skeleton/Skeleton.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/BoundaryCheck.h"
#include "RenderGraph/Frame/MemoryDemand.h"
#include "RenderGraph/Frame/OneShot.h"
#include "RenderGraph/Frame/PostChain.h"
#include "RenderGraph/Frame/Recipe.h"
#include "RenderGraph/Frame/Revision.h"
#include "RenderGraph/Frame/Variables.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/FrameClock.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "Utils/Switches.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/FaceTint.h"
#include "Snapshot/Publication.h"
#include "Utils/Setting.h"

#include <ORGModuleServices/ViolationPolicy.h>

#include "RenderGraph/Backend.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <functional>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace RenderGraph::Frame::Driver
{
	namespace
	{
		constexpr std::uint32_t kErrors = static_cast<std::uint32_t>(TapError::Count);

		struct State
		{
			bool installed = false;
			// OnBegin writes these at Begin, the render owner reads them.
			Description current{};
			Description previous{};
			bool began = false;
			std::array<bool, kSegments> tapped{};
			bool frozen = false;  // a frozen menu's background was asked for, so no more until no menu freezes the world
			std::atomic<std::uint64_t> freezeChanges{ 0 };  // frames where the engine's own test differed from Begin's
			std::mutex mutex;  // the log windows and kindChanges
			std::atomic<std::uint64_t> loadStart{ 0 };     // the frame a loading screen started in plus one, 0 for none
			std::uint64_t kindChanges = 0;
			struct RecordingLog
			{
				std::chrono::steady_clock::time_point start{};
				std::uint32_t lines = 0;
				std::uint64_t dropped = 0;
			};
			std::array<RecordingLog, kSegments> recordingLog{};
			std::array<RecordingLog, kSegments> switchLog{};
			std::unordered_map<std::string, std::uint64_t> untappable;  // per client, the frame its work last lagged with nothing on its way
		};

		/** @brief Logs up to 16 lines a segment in 5 s and counts the rest, logging the count once the window passes. */
		void WindowedLine(State::RecordingLog& a_log, std::string_view a_what, std::uint64_t a_frame, const std::function<void()>& a_line)
		{
			constexpr std::uint32_t kLines = 16;
			constexpr auto kWindow = std::chrono::seconds(5);
			const auto now = std::chrono::steady_clock::now();
			if (now - a_log.start >= kWindow) {
				if (a_log.dropped)
					logger::info("[ORG] declared frame: {} more {} were not logged in the {} s before frame {}", a_log.dropped, a_what,
						std::chrono::duration_cast<std::chrono::seconds>(kWindow).count(), a_frame);
				a_log = { now, 0, 0 };
			}
			if (++a_log.lines <= kLines)
				a_line();
			else
				++a_log.dropped;
		}

		State& Get()
		{
			static State state;
			return state;
		}

		thread_local bool t_inMovieTick = false;
		// Set inside the serving thread's loading screen loop (RunLoadingScreen).
		thread_local bool t_inLoadingLoop = false;
		// Set on a thread that renders published game snapshots (GameSnapshotRenderScope).
		thread_local bool t_rendersGameSnapshots = false;
		// The adopted snapshot's freeze test and the frame it was decided for, for Main's second test in the same Main::DrawFrame call.
		// Per thread: the Begin that decided it and the test run on the thread that called Main::DrawFrame.
		thread_local bool t_freezes = false;
		thread_local std::uint64_t t_freezesFrame = ~0ull;
		// Set at a movie tick's start, cleared once its Begin made the Bink frame current.
		thread_local bool t_movieFrameNext = false;

		/** @brief BSMoviePlayer::Tick (SE 87890, AE 90259) when the Bink hooks do not detour it. A frame it begins is a Bink frame. */
		struct PlayerTick
		{
			static std::uint64_t thunk(std::uintptr_t a_player, std::uintptr_t a_arg2, std::uintptr_t a_arg3, std::uintptr_t a_arg4)
			{
				const MovieTickScope frameKind;
				return func(a_player, a_arg2, a_arg3, a_arg4);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief ServingThread::RunLoadingScreen (SE 38085, AE 39039), the serving thread's loop: a Begin inside it is a loading screen's. */
		struct LoadingLoop
		{
			static void thunk()
			{
				Engine::Native::RenderThread::Park(Engine::Native::RenderThread::ParkReason::LoadingScreen);
				const bool outer = std::exchange(t_inLoadingLoop, true);
				func();
				t_inLoadingLoop = outer;
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/**
		 * @brief The producer of the frame Begin starts on this thread, when no game update stands for it. Begin is called by Main's
		 * frame (SE 35556, from Main::Update and a few cell-change paths), the loading loop (38085) and BSMoviePlayer::Tick. A Begin
		 * inside Main::Update's call of Main::DrawFrame adopts that update's snapshot (or repeats it in the cadence test mode), as does
		 * one on a thread that renders published game snapshots. The callers mark themselves; no thread identity is asked.
		 */
		std::optional<Snapshot::FrameSource> FrameOnlySource()
		{
			if (t_inMovieTick)
				return Snapshot::FrameSource::Movie;
			if (t_inLoadingLoop)
				return Snapshot::FrameSource::LoadingScreen;
			if (Snapshot::InGameUpdate() || t_rendersGameSnapshots)
				return std::nullopt;
			return Snapshot::FrameSource::MainThread;
		}

		/**
		 * @brief The kind of the frame Begin starts: the adopted snapshot's. A frozen menu draws the world behind it once (the
		 * PostChain::MenuBackground request), at its first frame with the world loaded. It draws it again when that frame's copy was
		 * not submitted, or when the copy's target is replaced while the menu is open.
		 */
		Kind DecideKind(State& a_state, bool& a_capture)
		{
			a_capture = false;
			const auto& snapshot = Snapshot::Current();
			if (!snapshot)
				Fatal("frame driver", "a frame began with no adopted snapshot");
			switch (snapshot->kind) {
			case Snapshot::FrameKind::Movie:
				return Kind::Bink;
			case Snapshot::FrameKind::Loading:
				return Kind::Loading;
			default:
				break;
			}
			t_freezes = snapshot->menus.freezesBackground;
			t_freezesFrame = FrameClock::BeginFrame();
			if (snapshot->kind != Snapshot::FrameKind::MenuOverWorld) {
				a_state.frozen = false;
				return snapshot->kind == Snapshot::FrameKind::World ? Kind::World : Kind::MainMenu;
			}
			const bool opened = !std::exchange(a_state.frozen, true);
			if (!Engine::GraphMode()) {
				// The engine draws and keeps the background itself, once.
				a_capture = opened && snapshot->worldLoaded;
				a_state.frozen = !opened || snapshot->worldLoaded;
				return Kind::FrozenWorld;
			}
			auto& background = PostChain::MenuBackground();
			if (opened)
				background.Request();
			a_capture = snapshot->worldLoaded && background.Due();
			// Main::DrawFrame draws the world behind the menu only while gIsInMenuMode2 is clear, and sets it when it has. A frame of
			// this kind is drawn by the game thread inside Main::DrawFrame, before that test.
			if (a_capture)
				*reinterpret_cast<bool*>(REL::RelocationID(516934, 403436).address()) = false;
			return Kind::FrozenWorld;
		}
	}

	/**
	 * @brief Makes Main's second freeze test return the adopted snapshot's, so the engine draws the frame the description has.
	 * Another thread can push a menu between the capture and the test through the UI message queue. The answer is the one this
	 * Main::DrawFrame call's own Begin decided, on this thread (no other thread's DecideKind is read).
	 */
	struct FreezeTestAtBegin
	{
		static bool thunk(RE::UI* a_ui)
		{
			const bool live = func(a_ui);
			if (!Engine::GraphMode() || t_freezesFrame != FrameClock::BeginFrame())
				return live;
			if (live != t_freezes && Get().freezeChanges.fetch_add(1, std::memory_order_relaxed) < 8)
				logger::info("[ORG] frame: the menu stack's freeze flag changed after frame {}'s snapshot ({} -> {}); the frame keeps the snapshot's answer",
					t_freezesFrame, t_freezes, live);
			return t_freezes;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	namespace
	{
		/**
		* @brief Renderer::Begin (SE 75460, AE 77245), on whichever thread renders the frame, inside Renderer::Lock. Native's render
		* thread runs StartRendererFrame without it and the engine's body only when it needs it (RenderThread). In the graph modes
		* that thread owns rendering until another one begins a frame (Engine::LoadingScreen). Then the frame clock moves, so OnBegin
		* reads the frame it starts. The thread that owns rendering adopts revisions (OnBegin).
		* Every frame adopts a snapshot: its game update's, or a frame-only one published here (Snapshot::CaptureFrame).
		*/
		struct RendererBegin
		{
			static void thunk(RE::BSGraphics::Renderer* a_renderer, std::uint32_t a_flags)
			{
				StartRendererFrame();
				func(a_renderer, a_flags);
				// Native: the face tint bakes' render half, where Main::DrawFrame called FaceGen::UpdatePending.
				Snapshot::FaceTint::RenderFrame();
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	void StartRendererFrame()
	{
		ZoneScopedN("CS.Frame.RendererBegin");
		// A late recording job owns its ticket and reads only its run, so it may still record while this frame adopts a new snapshot.
		// Code that reads the adopted state from a job is reported (ORG.LateRecord.WrongThread).
		if (Engine::GraphMode())
			FrameAnchors::ClaimRenderOwnership();
		RenderGraphRuntime::OnRendererBegin();
		// The render frame's snapshot, adopted once the frame clock moved, on every thread. A frame no game update stands for
		// publishes its own first. Both modes; guest adopts the one just published, on the same thread.
		if (const auto source = FrameOnlySource())
			Snapshot::CaptureFrame(*source);
		Snapshot::Adopt();
		Engine::Native::RenderThread::OnAdopted();
		// Native: a window resize is the adopted snapshot's event, applied at the frame's start with CS's resources. The engine's
		// resize never runs.
		if (std::uint32_t width = 0, height = 0; Snapshot::WindowResizeToApply(width, height))
			Engine::Native::RenderThread::ApplyWindowResize(width, height);
		// The menu states the frame reads are the snapshot's.
		const auto& adopted = *Snapshot::Current();
		globals::state->AdoptMenus(adopted.menus);
		// Background jobs may take every worker while no world frame renders, while Drawcall Limit Fix's
		// load hold keeps the world off screen, and while its play pipeline builds are queued, which a load's objects wait for.
		const bool dclfWide = wantsWideBackground && wantsWideBackground();
		SharedExecutor().SetBackgroundWide(!adopted.worldLoaded || adopted.menus.main || adopted.menus.loading || dclfWide);
		// The description (PostChain) and the upscaler read the window state the frame starts with.
		Upscaling::LatchWindowState();
		OnBegin();
	}

	void EngineBegin(RE::BSGraphics::Renderer* a_renderer, std::uint32_t a_flags)
	{
		RendererBegin::func(a_renderer, a_flags);
	}

	void Install()
	{
		auto& state = Get();
		state.installed = true;
		Boundary::Install();
		Revision::Install();
		if (Engine::GraphMode())
			logger::info("[ORG] render ownership: Renderer::Begin claims rendering for its thread; the thread that owns rendering adopts revisions; main-thread fragment sources adopt on the main thread only");
		stl::detour_thunk<RendererBegin>(REL::RelocationID(75460, 77245));
		if (!REL::Module::IsVR())
			stl::write_thunk_call<FreezeTestAtBegin>(REL::RelocationID(35556, 36555).address() + REL::Relocate(0x211, 0x217));
		if (!REL::Module::IsVR()) {
			stl::detour_thunk<LoadingLoop>(REL::RelocationID(38085, 39039));
			if (!LoadingLoop::func.address())
				Fatal("frame driver", "the serving thread's loading screen loop could not be hooked, so its frames could not be told apart");
		}
		// The Bink hooks mark their own ticks. Without them this detour only reads the kind.
		if (!REL::Module::IsVR() && !Engine::Bink::TickHooked())
			stl::detour_thunk<PlayerTick>(REL::RelocationID(87890, 90259));
		logger::info("[ORG] frame driver: each Renderer::Begin builds the frame's description (kind, slot, segments)");
	}

	bool Installed()
	{
		return Get().installed;
	}

	MovieTickScope::MovieTickScope() :
		outer(std::exchange(t_inMovieTick, true)),
		outerNext(std::exchange(t_movieFrameNext, true))
	{
		Engine::Native::RenderThread::Park(Engine::Native::RenderThread::ParkReason::MovieTick);
	}

	MovieTickScope::~MovieTickScope()
	{
		t_inMovieTick = outer;
		t_movieFrameNext = outerNext;
	}

	GameSnapshotRenderScope::GameSnapshotRenderScope() :
		outer(std::exchange(t_rendersGameSnapshots, true))
	{}

	GameSnapshotRenderScope::~GameSnapshotRenderScope()
	{
		t_rendersGameSnapshots = outer;
	}

	bool MovieFrameNext()
	{
		return t_inMovieTick && t_movieFrameNext;
	}

	void OnLoadingScreen(bool a_active)
	{
		auto& state = Get();
		Snapshot::OnLoadingScreen(a_active);
		// A load that starts inside a world frame ends that frame's world work where it is.
		if (a_active)
			state.loadStart.store(FrameClock::BeginFrame() + 1, std::memory_order_release);
	}

	bool LoadStartedThisFrame()
	{
		auto& state = Get();
		return state.loadStart.load(std::memory_order_acquire) == FrameClock::BeginFrame() + 1;
	}

	namespace
	{
		/**
		* @brief The missed-writer check, in development builds only. A bound CS::Setting whose value
		* changed with no raise is logged once and is a tap error. It only reports and never feeds a revision.
		*/
		void CheckSettingsWriters()
		{
#if !defined(CS_RELEASE_PROFILE)
			// A bound setting counts once two checks in a row see it unraised.
			static std::vector<CS::SettingVariableId> unraisedBefore;
			static std::set<CS::SettingVariableId> reported;
			auto unraised = CS::SettingRegistry::Unraised();
			for (const auto id : unraised)
				if (std::ranges::contains(unraisedBefore, id) && reported.insert(id).second) {
					logger::error("[ORG] missed settings writer: {} changed with no event", CS::SettingRegistry::Name(id));
					NoteTapError(TapError::MissedSettingsWriter, SegmentId::Count,
						fmt::format("the setting {} changed with no settings event", CS::SettingRegistry::Name(id)));
				}
			unraisedBefore = std::move(unraised);
#endif
		}
	}

	namespace
	{
		/**
		* @brief The one writer of the engine values the frame observes: whether the player is in an interior cell, and
		* the volumetric lighting volume size, from the adopted snapshot (the game thread took them). At each Begin. Writing the
		* same value is no event.
		*/
		void SampleEngine(const Snapshot::EngineValues& a_values)
		{
			if (!a_values.taken)
				return;
			(void)Vars::Set(Vars::Interior(), a_values.interior, "engine sampler");
			if (a_values.volumetricLighting) {
				const auto& size = a_values.volumetricLightingSize;
				(void)Vars::Set(Vars::VolumetricLightingSize(), Vars::Extent3D{ size[0], size[1], size[2] }, "engine sampler");
			}
		}
	}

	void OnBegin()
	{
		auto& state = Get();
		if (!state.installed)
			return;
		// The frame's adoption point. Versions, builds and registrations changed outside it are counted (BoundaryCheck.h).
		const Boundary::Scope boundary;
		// The thread that owns rendering adopts: the main thread, or a loading screen's or the startup movie's thread while it owns
		// rendering. The startup sequence runs on the movie's thread, and targets made again there register there.
		// Epochs that failed since the last Begin go to their owners here, never mid-frame. What they drop asks for builds below.
		{
			ZoneScopedN("CS.Frame.Begin.PollEpochFailures");
			RenderGraphRuntime::Get().PollEpochFailures();
		}
		// The engine values the frame observes, before the adoption, so a change is adopted in this Begin when nothing else waits.
		// The game thread took them into the snapshot; a loading screen's or a movie's frame keeps the last.
		{
			ZoneScopedN("CS.Frame.Begin.SampleEngine");
			if (const auto& snapshot = Snapshot::Current())
				SampleEngine(snapshot->engine);
		}
		// Every build asked for since the last adoption point is made here (Builds::Ask).
		{
			ZoneScopedN("CS.Frame.Begin.IssueAdoptionRequests");
			Builds::IssueAdoptionRequests();
		}
		// Before the adoption, so a request whose output is replaced now is not reported for the last frame.
		OneShot::CheckExpected();
		// The newest prepared frame revision switches in whole, before anything reads what it changes.
		Revision::AdoptLatest();
		// After the adoption, so the values it adopted are the ones compared.
		{
			ZoneScopedN("CS.Frame.Begin.CheckSettingsWriters");
			CheckSettingsWriters();
		}
		// A declared segment of the last frame whose tap never fired is a tap error.
		if (state.began)
			for (std::uint32_t s = 0; s < kSegments; ++s) {
				const auto& fields = state.current.segments[s];
				if (fields.declared && fields.graph && !state.tapped[s])
					NoteTapError(TapError::Missing, static_cast<SegmentId>(s), "the segment's end tap");
			}
		// CS_ORG_TAP_ERROR_TEST=<frame>: one tap error at the first Begin from that frame on, to test the error policy and the
		// menu's warning. Fatal unless CS_ORG_MISMATCH_FATAL=0 or a release build.
		static const std::uint64_t s_testErrorFrame = Switches::Number("CS_ORG_TAP_ERROR_TEST", 0);
		static bool s_testErrorDone = false;
		// The frame clock already moved, so this reads the frame Begin starts.
		const auto clock = FrameClock::Read();
		if (s_testErrorFrame && clock.beginFrame >= s_testErrorFrame && !std::exchange(s_testErrorDone, true))
			NoteTapError(TapError::Refused, SegmentId::Count, "CS_ORG_TAP_ERROR_TEST asked for one");
		Description next{};
		next.frame = clock.beginFrame;
		next.slot = clock.slot;
		next.parity = static_cast<std::uint32_t>(next.frame & 1);
		{
			ZoneScopedN("CS.Frame.Begin.DecideKind");
			next.kind = DecideKind(state, next.capture);
		}
		// In native mode the fragment sources' build points run here for a world frame, before the schedule is chosen. Guest mode
		// keeps them in the frame. Either way they only stage builds. No anchor runs an epoch of its own. CS stage builds attach in
		// AdoptLatest, and a source's with the fragment it adopts there, in both modes.
		if (Engine::Native::Requested() && FrameAnchors::IsRenderOwner() &&
			(next.kind == Kind::World || (next.kind == Kind::FrozenWorld && next.capture)))
			Revision::FragmentFrameStart(next.frame);
		ZoneNamedN(drawsWorldZone, "CS.Frame.Begin.FragmentsDrawWorld", true);
		next.sceneDraws = (next.kind == Kind::World || next.kind == Kind::FrozenWorld) && Revision::FragmentsDrawWorld();
		// Clears and copies the last frame left waiting are its tap errors, so this runs before the new frame is current.
		{
			ZoneScopedN("CS.Frame.Begin.Skeleton");
			RenderGraph::Engine::Skeleton::BeginFrame();
		}
		{
			const std::lock_guard lock(state.mutex);
			if (state.began && (next.kind != state.current.kind || next.sceneDraws != state.current.sceneDraws)) {
				// Kind changes are rare, but a flapping test would flood the log.
				if (++state.kindChanges <= 256 || state.kindChanges % 1000 == 0) {
					const auto recipe = Recipes::DiffKinds(state.current.kind, state.current.capture, next.kind, next.capture);
					logger::info("[ORG] frame kind: {} (frame {}{}){}{}", DiffFrame(state.current, next), next.frame, next.capture ? ", draws the frozen background" : "",
						recipe.empty() ? "" : "; ", recipe);
				}
			}
			if (!state.began)
				logger::info("[ORG] frame kind: {} (frame {}, the first frame described)", KindName(next.kind), next.frame);
		}
		// The new frame is current from here, so per-slot reads use this frame's slot. Other threads read the frame clock.
		state.previous = state.current;
		state.current = next;
		// A movie tick's work from here is the Bink frame's, which is now current.
		t_movieFrameNext = false;
		state.tapped.fill(false);
		MemoryDemand::OnBegin(state.current.kind);
		{
			ZoneScopedN("CS.Frame.Begin.PostChain");
			PostChain::OnBegin(state.current);
		}
		// Recheck the recipe when a build of one of its epochs attached.
		if (Engine::GraphMode() && FrameAnchors::IsRenderOwner())
			if (auto* host = RenderGraphRuntime::Get().Host())
				Recipes::Check(*host);
		{
			ZoneScopedN("CS.Frame.Begin.Anchors");
			FrameAnchors::BeginFrame(state.current);
		}
		{
			ZoneScopedN("CS.Frame.Begin.ImageSpace");
			Engine::ImageSpace::OnFrameBegin();
		}
		state.began = true;
	}

	const Description& Current()
	{
		// The render thread's frame: a pass recorded on a late recording worker reads its run instead.
		if (org::runtime::OnLateRecordingWorker()) [[unlikely]]
			org::runtime::NoteOnLateRecordingWorker("Frame::Driver::Current()");
		return Get().current;
	}

	const char* TapErrorName(TapError a_error)
	{
		switch (a_error) {
		case TapError::NotDeclared:
			return "not declared";
		case TapError::Repeated:
			return "repeated";
		case TapError::NotInDescription:
			return "not in the description";
		case TapError::Missing:
			return "missing";
		case TapError::SlotMismatch:
			return "slot mismatch";
		case TapError::StaleRecording:
			return "stale recording";
		case TapError::HostSkipped:
			return "host skipped";
		case TapError::HostMissing:
			return "host missing";
		case TapError::LostToBuild:
			return "lost to a build";
		case TapError::InstanceNotDeclared:
			return "instance not declared";
		case TapError::NoPass:
			return "no CS pass";
		case TapError::Refused:
			return "refused";
		case TapError::Untappable:
			return "not tappable";
		case TapError::Starved:
			return "staged build starved";
		case TapError::Unbacked:
			return "unbacked engine target used";
		case TapError::NotExecuted:
			return "run not executed";
		case TapError::OwnEpoch:
			return "own epoch";
		case TapError::MissedSettingsWriter:
			return "missed settings writer";
		case TapError::OutsideAdoption:
			return "outside the adoption point";
		case TapError::ClientInputChanged:
			return "client input changed after it drew";
		case TapError::LateChange:
			return "late change";
		case TapError::EngineDraw:
			return "engine draw on D3D11";
		case TapError::EngineWork:
			return "engine work on D3D11";
		case TapError::Uncovered:
			return "uncovered epoch";
		case TapError::SceneMismatch:
			return "scene mismatch";
		case TapError::DrawInputs:
			return "draw inputs incomplete";
		case TapError::OutsideLedgers:
			return "work outside the ledgers";
		case TapError::UndeclaredAccess:
			return "undeclared access";
		case TapError::D3D11Path:
			return "D3D11 path in a graph mode";
		case TapError::Untaken:
			return "one-time work not taken";
		default:
			return "?";
		}
	}

	const char* TapErrorMeaning(TapError a_error)
	{
		switch (a_error) {
		case TapError::NotDeclared:
			return "a segment's tap fired in a frame whose description does not contain the segment";
		case TapError::Repeated:
			return "a segment's tap fired a second time in one frame";
		case TapError::NotInDescription:
			return "a client had work at a tap whose passes the frame's description turned off";
		case TapError::Missing:
			return "the frame declared a segment, and its tap did not fire by the next Begin";
		case TapError::SlotMismatch:
			return "a segment's run was not the frame slot's published copy";
		case TapError::StaleRecording:
			return "a recording bound a version that a slot replaced while it was made";
		case TapError::HostSkipped:
			return "a clear or copy waiting for its host epoch saw another epoch submitted first";
		case TapError::HostMissing:
			return "a clear or copy was still waiting for its host epoch at the next Begin";
		case TapError::LostToBuild:
			return "a build of a segment's graph took back its held ticket between two taps";
		case TapError::InstanceNotDeclared:
			return "a step's hook fired more often in one segment run than the frame declared instances of its client";
		case TapError::NoPass:
			return "an engine effect step fired, and CS has no pass for that step";
		case TapError::Refused:
			return "a client could not draw the engine's work at its hook";
		case TapError::Untappable:
			return "a step's client is not in the build its stage runs, and no build with it is coming";
		case TapError::Starved:
			return "a staged build's recordings were asked for again and again, so it would never switch in";
		case TapError::Unbacked:
			return "GPU work reached an engine target that has no memory";
		case TapError::NotExecuted:
			return "a skeleton clear or copy run did not execute what it took";
		case TapError::OwnEpoch:
			return "an anchor would run an epoch of its own";
		case TapError::MissedSettingsWriter:
			return "a feature's size settings changed with no settings event";
		case TapError::OutsideAdoption:
			return "a version was adopted or a build attached outside the frame's adoption point";
		case TapError::ClientInputChanged:
			return "what a client's graphs are built for changed after it first drew";
		case TapError::LateChange:
			return "a registration or structural build request came inside the frame, outside its adoption point";
		case TapError::EngineDraw:
			return "an engine draw reached the D3D11 context, which graph mode has no path for";
		case TapError::EngineWork:
			return "engine work (a clear, copy, map or query) reached the D3D11 context, and graph mode has no place for it";
		case TapError::Uncovered:
			return "work DCLF must draw was not drawn while DCLF draws";
		case TapError::SceneMismatch:
			return "a Drawcall Limit Fix scene check found tracked state that the scene does not match";
		case TapError::DrawInputs:
			return "a Drawcall Limit Fix draw's inputs were incomplete";
		case TapError::OutsideLedgers:
			return "the native immediate context ran work on a resource no graph pass or graph resource orders";
		case TapError::UndeclaredAccess:
			return "CS gave a shader a raw index or ref of a resource no pass declared, so the graph does not order it";
		case TapError::D3D11Path:
			return "a client the graph runs reached its D3D11 path, which graph mode never takes";
		case TapError::Untaken:
			return "work that must happen once was due, and the frame had no pass that took it";
		default:
			return "the frame did not match its schedule";
		}
	}

	const char* ModeName()
	{
		if (!Engine::GraphMode())
			return "D3D11 mode";
		if (!Engine::Native::Requested())
			return "guest mode";
		if (::RenderGraph::Backend::IsD3D12())
			return "native D3D12 mode";
		return "native Vulkan mode";
	}

	namespace
	{
		/** @brief "RenderGraph/FrameAnchors.cpp:1985": the path from src/ on, and the line. */
		std::string SiteOf(const std::source_location& a_where)
		{
			std::string_view file = a_where.file_name();
			for (const std::string_view root : { "src/", "src\\" })
				if (const auto at = file.rfind(root); at != std::string_view::npos) {
					file.remove_prefix(at + root.size());
					break;
				}
			return fmt::format("{}:{}", file, a_where.line());
		}

		/**
		* @brief The violation policy: tap errors by TapError kind, fatal with MismatchFatal, and the session's violation warnings.
		* Made at its first use, which reads MismatchFatal.
		*/
		org::services::ViolationPolicy& Violations()
		{
			static org::services::ViolationPolicy s_policy({
				.kinds = kErrors,
				.fatal = MismatchFatal(),
				.onFatal = [](std::string_view a_message) {
					RenderGraph::Fatal("frame tap error", fmt::format("{} Development builds stop here (CS_ORG_MISMATCH_FATAL=0 logs it instead).", a_message));
				},
				.errorLabel = "[ORG] frame tap error",
				.firstNote = "Its work is not drawn. Later errors of this kind are counted, not logged.",
				.warningLabel = "[ORG] rule violation warning raised",
				.warningNote = "The menu shows it until the game exits",
			});
			return s_policy;
		}
	}

	void RaiseViolationWarning(std::string_view a_kind)
	{
		Violations().RaiseWarning(a_kind);
	}

	std::vector<std::string> ViolationWarnings()
	{
		return Violations().Warnings();
	}

	bool MismatchFatal()
	{
		static const bool fatal = [] {
#if defined(CS_RELEASE_PROFILE)
			bool on = false;
#else
			bool on = true;
#endif
			if (Switches::IsSet("CS_ORG_MISMATCH_FATAL"))
				on = !Switches::Off("CS_ORG_MISMATCH_FATAL");
			logger::info("[ORG] declared frame: a mismatch between the schedule and the engine {} (CS_ORG_MISMATCH_FATAL=0/1)",
				on ? "stops the game" : "is logged once per kind, raises a menu warning, and its work is not drawn");
			return on;
		}();
		return fatal;
	}

	void NoteTapError(TapError a_error, SegmentId a_segment, std::string_view a_what, const std::source_location& a_where)
	{
		auto& state = Get();
		const auto where = a_segment < SegmentId::Count ? fmt::format("{} segment", SegmentName(a_segment)) : std::string("hosted work");
		// The full error. A test greps "[ORG] frame tap error".
		const auto message = fmt::format("{}: {} (tap error: {}). Frame {} ({}, slot {}), {}: {}. Raised at {}.", ModeName(),
			TapErrorMeaning(a_error), TapErrorName(a_error), state.current.frame, KindName(state.current.kind), state.current.slot, where, a_what,
			SiteOf(a_where));
		// Fatal with MismatchFatal. Otherwise counted: one line per kind for the session, and the menu warning.
		if (Violations().Note(static_cast<std::uint32_t>(a_error), message) == org::services::ViolationPolicy::Outcome::First)
			RaiseViolationWarning(fmt::format("tap error: {}", TapErrorName(a_error)));
	}

	void NoteUnbackedUse(std::string_view a_target, std::string_view a_what, const std::source_location& a_where)
	{
		if (!MismatchFatal()) {
			static std::mutex lock;
			static std::set<std::string, std::less<>> logged;
			std::scoped_lock guard(lock);
			if (logged.size() < 64 && logged.emplace(a_target).second)
				logger::error("[ORG] unbacked engine target used: {}; the operation is skipped (logged once per target)", a_what);
		}
		NoteTapError(TapError::Unbacked, SegmentId::Count, a_what, a_where);
	}

	bool NoteTap(SegmentId a_segment, std::string_view a_tap)
	{
		auto& state = Get();
		const auto s = static_cast<std::size_t>(a_segment);
		if (state.tapped[s]) {
			NoteTapError(TapError::Repeated, a_segment, a_tap);
			return false;
		}
		state.tapped[s] = true;
		return true;
	}

	void NoteRecording(SegmentId a_segment, std::uint64_t a_frame, std::string_view a_reason)
	{
		auto& state = Get();
		const std::lock_guard lock(state.mutex);
		// A steady scene asks for no recordings, so a flapping field shows up here.
		WindowedLine(state.recordingLog[static_cast<std::size_t>(a_segment)], fmt::format("recordings of the {} segment", SegmentName(a_segment)), a_frame, [&] {
			logger::info("[ORG] declared frame: the {} segment is recorded for a new description (frame {}): {}", SegmentName(a_segment), a_frame, a_reason);
		});
	}

	void NoteSwitch(SegmentId a_segment, std::uint64_t a_frame, std::uint32_t a_slot, std::uint64_t a_lag, std::string_view a_what)
	{
		StallProbe::OnStageSwitch();
		auto& state = Get();
		const std::lock_guard lock(state.mutex);
		WindowedLine(state.switchLog[static_cast<std::size_t>(a_segment)], fmt::format("schedule switches of the {} segment", SegmentName(a_segment)), a_frame, [&] {
			logger::info("[ORG] schedule: the {} segment switches in frame {} (slot {}, {} frames after a slot began to wait for it): {}", SegmentName(a_segment), a_frame,
				a_slot, a_lag, a_what);
		});
	}

	void NoteStepLag(SegmentId a_segment, std::string_view a_client, std::string_view a_what)
	{
		auto& state = Get();
		auto& seen = state.untappable[std::string(a_client)];
		if (FrameAnchors::Place(a_client).MayLag()) {
			seen = 0;
			return;
		}
		// Work a build left out lags one frame while the next description asks for it.
		// If nothing is on its way by the next frame, it would never be drawn.
		const auto frame = state.current.frame;
		if (seen + 1 != frame) {
			if (seen != frame)
				seen = frame;
			return;
		}
		NoteTapError(TapError::Untappable, a_segment,
			fmt::format("{}: its client {} is not in the build the stage runs, and in the frame after the engine first drew it the stage runs its "
						"current schedule with no build of the client on its way; it would never be drawn",
				a_what, a_client));
	}

}
