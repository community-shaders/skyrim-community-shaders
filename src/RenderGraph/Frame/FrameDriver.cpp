#include "RenderGraph/Frame/FrameDriver.h"
#include "Render/Runtime/LateRecordingThread.h"

#include "Features/Upscaling.h"
#include "Globals.h"
#include "State.h"

#include "EnginePorts/ImageSpace/ImageSpace.h"
#include "EnginePorts/ImageSpace/PostChain.h"
#include "EnginePorts/Skeleton/Skeleton.h"
#include "RenderGraph/Async/Lanes.h"
#include "RenderGraph/BuildManager.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/Frame/BoundaryCheck.h"
#include "RenderGraph/Frame/MemoryDemand.h"
#include "RenderGraph/Frame/OneShot.h"
#include "RenderGraph/Frame/Recipe.h"
#include "RenderGraph/Frame/Revision.h"
#include "RenderGraph/Frame/SlotParity.h"
#include "RenderGraph/Frame/Variables.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/FrameAnchorsHost.h"
#include "RenderGraph/FrameClock.h"
#include "RenderGraph/Native/Native.h"
#include "RenderGraph/Native/RenderThread.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/FaceTint.h"
#include "Snapshot/Publication.h"
#include "Utils/Setting.h"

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
		struct State
		{
			// OnBegin writes these at Begin, the render owner reads them.
			Description current{};
			std::uint64_t previousFrame = 0;  // the frame before the current one
			bool began = false;
			std::array<bool, kSegments> tapped{};
			bool frozen = false;                            // a frozen menu's background was asked for: no more until no menu freezes the world
			std::atomic<std::uint64_t> freezeChanges{ 0 };  // frames where the engine's own test differed from Begin's
			std::mutex mutex;                               // the log windows and kindChanges
			std::atomic<std::uint64_t> loadStart{ 0 };      // the frame a loading screen started in plus one, 0 for none
			std::uint64_t kindChanges = 0;
			struct RecordingLog
			{
				std::chrono::steady_clock::time_point start{};
				std::uint32_t lines = 0;
				std::uint64_t dropped = 0;
			};
			std::array<RecordingLog, kSegments> recordingLog{};
			std::array<RecordingLog, kSegments> switchLog{};
			std::unordered_map<std::string, std::uint64_t> untappable;  // per client, the last frame its work was left out with no build on its way
		};

		/** @brief Logs up to 16 lines a segment in 5 s and counts the rest. */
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
		thread_local bool t_inLoadingLoop = false;
		thread_local bool t_rendersGameSnapshots = false;
		// The adopted snapshot's freeze test, for Main's second test in the same Main::DrawFrame call, which runs on this thread too.
		thread_local bool t_freezes = false;
		thread_local std::uint64_t t_freezesFrame = ~0ull;
		// From a movie tick's start until its Begin made the Bink frame current.
		thread_local bool t_movieFrameNext = false;

		/** @brief ServingThread::RunLoadingScreen (SE 38085, AE 39039): a Begin inside it is a loading screen's. */
		struct LoadingLoop
		{
			static void thunk()
			{
				Engine::Native::RenderThread::Park();
				const bool outer = std::exchange(t_inLoadingLoop, true);
				func();
				t_inLoadingLoop = outer;
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief ServingThread::SetLoadingScreenActive (SE 34552, AE 35407), on the main thread. A call with false returns after the loop's
		*  last iteration. */
		struct SetLoadingScreenActive
		{
			static void thunk(bool a_active)
			{
				if (a_active) {
					Snapshot::OnLoadingScreen(true);
					// A load that starts inside a world frame ends that frame's world work where it is.
					Get().loadStart.store(FrameClock::BeginFrame() + 1, std::memory_order_release);
				}
				func(a_active);
				if (!a_active)
					Snapshot::OnLoadingScreen(false);
				logger::info("[ORG] loading screen: {}", a_active ? "the serving thread renders until the load ends" : "the load ended; the main thread's next frame takes rendering back");
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/**
		 * @brief The source of the frame Begin starts on this thread, or null when it draws a game update's snapshot. Besides Main's frame
		 * (SE 35556), the loading loop (38085) and BSMoviePlayer::Tick call Begin. They mark themselves, so no thread identity is asked.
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
		 * @brief The kind of the frame Begin starts. A frozen menu draws the world behind it once, and again when that frame's copy was not
		 * submitted or its target is replaced while the menu is open.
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
				// The world behind a menu that is open when the load ends is another one.
				a_state.frozen = false;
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
			auto& background = Engine::PostChain::MenuBackground();
			if (opened)
				background.Request();
			a_capture = snapshot->worldLoaded && background.Due();
			return Kind::FrozenWorld;
		}
	}

	/**
	 * @brief Main's second freeze test, answered with the adopted snapshot's: another thread can push a menu between the capture and the
	 * test, and the engine must draw the frame the description has.
	 */
	struct FreezeTestAtBegin
	{
		static bool thunk(RE::UI* a_ui)
		{
			const bool live = func(a_ui);
			if (t_freezesFrame != FrameClock::BeginFrame())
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
		/** @brief Renderer::Begin (SE 75460, AE 77245), on whichever thread renders the frame, inside Renderer::Lock. Native's render thread
		*  mostly skips it. */
		struct RendererBegin
		{
			static void thunk(RE::BSGraphics::Renderer* a_renderer, std::uint32_t a_flags)
			{
				StartRendererFrame();
				func(a_renderer, a_flags);
				globals::state->BeginRender();
				// Where Main::DrawFrame called FaceGen::UpdatePending.
				Snapshot::FaceTint::RenderFrame();
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	void StartRendererFrame()
	{
		ZoneScopedN("CS.Frame.RendererBegin");
		// Late recording jobs may still run while this frame adopts a new snapshot: each reads only its own run.
		FrameAnchors::ClaimRenderOwnership();
		RenderGraphRuntime::OnRendererBegin();
		// Adopted once the frame clock moved. A frame no game update stands for publishes its own snapshot first.
		if (const auto source = FrameOnlySource())
			Snapshot::CaptureFrame(*source);
		Snapshot::Adopt();
		Engine::Native::RenderThread::OnAdopted();
		// The engine's own resize never runs.
		Engine::Native::RenderThread::ApplyWindowResize();
		const auto& adopted = *Snapshot::Current();
		globals::state->AdoptMenus(adopted.menus);
		// Background jobs may take every worker while no world frame renders, and while Drawcall Limit Fix holds a load for its queued builds.
		const bool dclfWide = wantsWideBackground && wantsWideBackground();
		SharedExecutor().SetBackgroundWide(!adopted.worldLoaded || adopted.menus.main || adopted.menus.loading || dclfWide);
		// Before the description (PostChain) and the upscaler read it.
		Upscaling::LatchWindowState();
		OnBegin();
	}

	void EngineBegin(RE::BSGraphics::Renderer* a_renderer, std::uint32_t a_flags)
	{
		RendererBegin::func(a_renderer, a_flags);
	}

	void Install()
	{
		Boundary::Install();
		Revision::Install();
		logger::info("[ORG] render ownership: Renderer::Begin claims rendering for its thread; the thread that owns rendering adopts revisions; main-thread fragment sources adopt on the main thread only");
		stl::detour_thunk<RendererBegin>(REL::RelocationID(75460, 77245));
		stl::write_thunk_call<FreezeTestAtBegin>(REL::RelocationID(35556, 36555).address() + REL::Relocate(0x211, 0x217));
		stl::detour_thunk<SetLoadingScreenActive>(REL::RelocationID(34552, 35407));
		stl::detour_thunk<LoadingLoop>(REL::RelocationID(38085, 39039));
		if (!LoadingLoop::func.address())
			Fatal("frame driver", "the serving thread's loading screen loop could not be hooked, so its frames could not be told apart");
		logger::info("[ORG] frame driver: each Renderer::Begin builds the frame's description (kind, slot, segments)");
	}

	MovieTickScope::MovieTickScope() :
		outer(std::exchange(t_inMovieTick, true)),
		outerNext(std::exchange(t_movieFrameNext, true))
	{
		Engine::Native::RenderThread::Park();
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

	bool LoadStartedThisFrame()
	{
		auto& state = Get();
		return state.loadStart.load(std::memory_order_acquire) == state.current.frame + 1;
	}

	bool LoadStartedLastFrame()
	{
		auto& state = Get();
		return state.loadStart.load(std::memory_order_acquire) == state.previousFrame + 1;
	}

	namespace
	{
		/** @brief The missed-writer check: a bound CS::Setting that changed with no raise is a tap error, once. */
		void CheckSettingsWriters()
		{
#if !defined(CS_RELEASE_PROFILE)
			// A bound setting counts once two checks in a row see it unraised.
			static std::vector<CS::SettingVariableId> unraisedBefore;
			static std::set<CS::SettingVariableId> reported;
			auto unraised = CS::SettingRegistry::Unraised();
			for (const auto id : unraised)
				if (std::ranges::contains(unraisedBefore, id) && reported.insert(id).second) {
					logger::error("[ORG] missed settings writer: {} changed with no event", Vars::Store().Name(id));
					NoteTapError(TapError::MissedSettingsWriter, SegmentId::Count,
						fmt::format("{} changed with no settings event", Vars::Store().Name(id)));
				}
			unraisedBefore = std::move(unraised);
#endif
		}

		/** @brief The one writer of the engine values the frame observes. The game thread took them into the snapshot. */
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
		// The frame's adoption point: what changes versions, builds or registrations outside it is counted (BoundaryCheck.h).
		const Boundary::Scope boundary;
		// Failed epochs go to their owners here, never mid-frame. What they drop asks for builds below.
		{
			ZoneScopedN("CS.Frame.Begin.PollEpochFailures");
			RenderGraphRuntime::Get().PollEpochFailures();
		}
		// Before the adoption, so a change is adopted in this Begin when nothing else waits.
		{
			ZoneScopedN("CS.Frame.Begin.SampleEngine");
			if (const auto& snapshot = Snapshot::Current())
				SampleEngine(snapshot->engine);
		}
		{
			ZoneScopedN("CS.Frame.Begin.IssueAdoptionRequests");
			Builds::IssueAdoptionRequests();
		}
		// Before the adoption, so a request whose output is replaced now is not reported for the last frame.
		OneShot::CheckExpected();
		Revision::AdoptLatest();
		// Compares the values just adopted.
		{
			ZoneScopedN("CS.Frame.Begin.CheckSettingsWriters");
			CheckSettingsWriters();
		}
		// Unless a loading screen cut that frame short, every declared segment's tap must have fired.
		if (state.began && !LoadStartedThisFrame())
			for (std::uint32_t s = 0; s < kSegments; ++s) {
				const auto& fields = state.current.segments[s];
				if (fields.declared && fields.graph && !state.tapped[s])
					NoteTapError(TapError::Missing, static_cast<SegmentId>(s), "the segment's end tap");
			}
		const auto clock = FrameClock::Read();
		Description next{};
		next.frame = clock.beginFrame;
		next.slot = clock.slot;
		static_assert(FrameClock::kSlots % 2 == 0, "a slot must always have the same parity");
		next.parity = ParityOfSlot(next.slot);
		{
			ZoneScopedN("CS.Frame.Begin.DecideKind");
			next.kind = DecideKind(state, next.capture);
			// Main::DrawFrame draws the world behind the menu only while gIsInMenuMode2 is clear, and sets it after.
			if (next.capture)
				*reinterpret_cast<bool*>(REL::RelocationID(516934, 403436).address()) = false;
		}
		// The fragment sources stage their builds here, before the schedule is chosen. AdoptLatest attaches them.
		if (FrameAnchors::IsRenderOwner() && next.DrawsWorld())
			Revision::FragmentFrameStart(next.frame);
		ZoneNamedN(drawsWorldZone, "CS.Frame.Begin.FragmentsDrawWorld", true);
		next.sceneDraws = (next.kind == Kind::World || next.kind == Kind::FrozenWorld) && Revision::FragmentsDrawWorld();
		// Before the new frame is current: clears and copies the last frame left waiting are its tap errors.
		{
			ZoneScopedN("CS.Frame.Begin.Skeleton");
			RenderGraph::Engine::Skeleton::BeginFrame();
		}
		{
			const std::lock_guard lock(state.mutex);
			if (state.began && (next.kind != state.current.kind || next.sceneDraws != state.current.sceneDraws)) {
				if (++state.kindChanges <= 256 || state.kindChanges % 1000 == 0)
					logger::info("[ORG] frame kind: {} (frame {}{})", DiffFrame(state.current, next), next.frame, next.capture ? ", draws the frozen background" : "");
			}
			if (!state.began)
				logger::info("[ORG] frame kind: {} (frame {}, the first frame described)", KindName(next.kind), next.frame);
		}
		state.previousFrame = state.current.frame;
		state.current = next;
		SetTapErrorFrame(next);
		t_movieFrameNext = false;
		state.tapped.fill(false);
		MemoryDemand::OnBegin(state.current.kind);
		{
			ZoneScopedN("CS.Frame.Begin.PostChain");
			Engine::PostChain::OnBegin(state.current);
		}
		if (FrameAnchors::IsRenderOwner())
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
		// A pass recorded on a late recording worker reads its run instead.
		if (org::runtime::OnLateRecordingWorker()) [[unlikely]]
			org::runtime::NoteOnLateRecordingWorker("Frame::Driver::Current()");
		return Get().current;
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
		// A steady scene asks for no recordings, so many of these mean a flapping field.
		WindowedLine(state.recordingLog[static_cast<std::size_t>(a_segment)], fmt::format("recordings of the {} segment", SegmentName(a_segment)), a_frame, [&] {
			logger::info("[ORG] declared frame: the {} segment is recorded for a new description (frame {}): {}", SegmentName(a_segment), a_frame, a_reason);
		});
	}

	void NoteSwitch(SegmentId a_segment, std::uint64_t a_frame, std::uint32_t a_slot, std::uint64_t a_lag, std::string_view a_what)
	{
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
		// The build may be one frame behind the description. With nothing on its way by the next frame, the work would never be drawn.
		const auto frame = state.current.frame;
		if (seen + 1 != frame) {
			seen = frame;
			return;
		}
		NoteTapError(TapError::Untappable, a_segment,
			fmt::format("{}: its client {} is not in the build the stage runs, and in the frame after the engine first drew it the stage runs its "
						"current schedule with no build of the client on its way; it would never be drawn",
				a_what, a_client));
	}
}
