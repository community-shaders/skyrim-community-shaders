#include "Snapshot/Publication.h"
#include "Snapshot/Holders.h"

#include "Snapshot/CopyGroup.h"
#include "Snapshot/CoreFrame.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/FaceTint.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/GameCamera.h"
#include "Snapshot/MotionTrace.h"
#include "Snapshot/PrecipitationOcclusion.h"
#include "Snapshot/PresentationClock.h"
#include "Snapshot/Retire.h"
#include "Snapshot/SideEffects.h"
#include "Snapshot/UiCommandStream.h"
#include "StallProbe.h"
#include "State.h"
#include "Testing/Testing.h"

#include "RenderGraph/Async/LatestSlot.h"
#include "EnginePorts/MainTick.h"
#include "RenderGraph/Native/Native.h"
#include "RenderGraph/Native/RenderScene.h"
#include "RenderGraph/Native/PluginPresents.h"
#include "RenderGraph/Native/RenderThread.h"
#include "RenderGraph/Native/WaterEffects.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/FrameClock.h"
#include "RenderGraph/Mode.h"
#include "Scheduling/EngineTrace.h"
#include "Simulation/Lane/Lane.h"
#include "Simulation/Lane/Physics.h"
#include "Simulation/Publication.h"
#include "Simulation/Step.h"
#include "Utils/AtomicStats.h"
#include "Utils/GameThread.h"
#include "Utils/MenuState.h"
#include "Utils/Switches.h"
#include "Utils/VersionedRelocation.h"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace Snapshot
{
	namespace Trace = Scheduling::EngineTrace;

	const char* FrameKindName(FrameKind a_kind)
	{
		switch (a_kind) {
		case FrameKind::World:
			return "world";
		case FrameKind::MenuOverWorld:
			return "menu over world";
		case FrameKind::MainMenu:
			return "main menu";
		case FrameKind::Loading:
			return "loading";
		case FrameKind::Movie:
			return "movie";
		default:
			return "?";
		}
	}

	namespace
	{
		// A main camera move larger than this in one game update is a cut (game units; a sprint is about 10 a frame).
		constexpr float kCutDistance = 512.0f;
		// A turn larger than this in one update is a cut: cos(60 degrees).
		constexpr float kCutTurnCos = 0.5f;
		// A player move larger than this in one update without a loading screen is a teleport.
		constexpr float kTeleportDistance = FrameCamera::kJumpDistance;
		// The side effects log one line per this many game updates (native).
		constexpr std::uint64_t kSideEffectLineUpdates = 600;

		/** @brief The cadence test mode, parsed once. */
		struct Cadence
		{
			enum class Mode : std::uint8_t
			{
				Off,
				Repeat,
				Drop
			};
			Mode mode = Mode::Off;
			std::uint32_t n = 1;
		};

		/** @brief The producers' state. The thread that holds the publish claim (g_publishing). */
		struct Producer
		{
			std::vector<CaptureFn> captures;
			std::vector<CaptureFn> firstFrames;  // RegisterFirstFramesCapture
			std::vector<UnrenderedFn> unrendered;
			std::vector<UpdateEndFn> updateEnds;
			std::shared_ptr<const FrameSnapshot> previous;  // the last published, adopted or not
			std::shared_ptr<const FrameSnapshot> building;  // the newest game update's (Capture), never a frame-only one
			std::shared_ptr<const FrameSnapshot> dropped;   // a routed update the cadence test mode dropped, not published
			std::shared_ptr<const FrameSnapshot> updateEnd;  // the update's snapshot for its end at the frame-job wait (UpdateEndAtTick)
			bool stepsAtTick = false;                         // a routed update's test steps run there too
			std::uint64_t nextId = 1;
			RE::FormID previousCell = 0;  // the player's cell at the previous update, by form id (an address can be reused)
			RE::FormID previousWorld = 0;  // its worldspace, 0 for an interior
			RE::NiPoint3 previousPlayer{};
			bool havePlayer = false;
			std::uint64_t updates = 0;  // game updates seen by the cadence mode
			std::uint64_t lineUpdates = 0;  // game updates since the start, for the periodic lines
		};

		/** @brief Counters since the last load's line. Atomic: the render side adds to them too. */
		struct Stats
		{
			std::atomic<std::uint64_t> published{ 0 }, frameOnly{ 0 }, replaced{ 0 }, adopted{ 0 }, repeats{ 0 }, renders{ 0 };
			std::atomic<std::uint64_t> blocksShared{ 0 }, blocksMade{ 0 }, captureNs{ 0 };
			std::atomic<std::uint32_t> mostFolded{ 0 };
		};

		/** @brief The render side's state. Render owner (the thread whose Begin adopted the current snapshot). */
		struct Consumer
		{
			std::shared_ptr<const FrameSnapshot> current;
			RenderIdentity render{};
			std::chrono::steady_clock::time_point lastAdopt{};
			std::uint64_t windowSizeServed = 0;  // the newest window size request this render side asked the renderer for
		};

		// The producer, the consumer and the slot hold snapshots, whose blocks may hold engine references. They are never destroyed:
		// nothing may release engine objects while the process is torn down.
		Producer& Game()
		{
			static auto* producer = new Producer;
			return *producer;
		}

		Consumer& RenderSide()
		{
			static auto* consumer = new Consumer;
			return *consumer;
		}

		Stats& Counters()
		{
			static Stats stats;
			return stats;
		}

		// Latest wins. The producer takes back what the consumer did not adopt before it posts the next (Publish), so the two only
		// ever exchange the pointer: one producer at a time (g_publishing), one consumer. Whole when it is posted: Publish has joined the events
		// and the ticket's steps of the ones not adopted, on the thread that may let go of them.
		RenderGraph::Frame::LatestSlot<std::shared_ptr<const FrameSnapshot>, RenderGraph::Frame::WholeValue>& Slot()
		{
			static auto* slot = new RenderGraph::Frame::LatestSlot<std::shared_ptr<const FrameSnapshot>, RenderGraph::Frame::WholeValue>;
			return *slot;
		}

		std::atomic<std::uint64_t> g_currentId{ 0 };
		std::atomic<std::uint64_t> g_lastGameId{ 0 };       // the newest game update's snapshot id published
		// The window proc's newest resize request: the size (width in the low word) and its serial, the serial stored last.
		std::atomic<std::uint64_t> g_windowSize{ 0 };
		std::atomic<std::uint64_t> g_windowSizeSerial{ 0 };

		/** @brief The newest resize request, for the snapshot being built. A request racing in may pair an older serial with its size: harmless. */
		WindowSize PendingWindowSize()
		{
			WindowSize size{};
			size.serial = g_windowSizeSerial.load(std::memory_order_acquire);
			const auto packed = g_windowSize.load(std::memory_order_acquire);
			size.width = static_cast<std::uint32_t>(packed);
			size.height = static_cast<std::uint32_t>(packed >> 32);
			return size;
		}
		// Set while a producer builds and publishes. The game update's publish and the frame-only ones never overlap (Publication.h),
		// so finding it set is fatal: a producer never waits.
		std::atomic_flag g_publishing;
		thread_local bool t_inGameUpdate = false;
		// Guest: the renders this update's copy group is sealed with at the next present (the last render's), 0 for none. Main thread.
		std::uint32_t g_sealAtPresent = 0;
		bool g_sealedAtPresent = false;
		std::atomic<bool> g_loadStartedPending{ false };
		std::atomic<bool> g_loadEndedPending{ false };

		const Cadence& CadenceMode()
		{
			static const Cadence cadence = [] {
				Cadence parsed{};
				const auto value = ::Switches::Value("CS_SNAPSHOT_CADENCE");
				if (value.empty())
					return parsed;
				const auto colon = value.find(':');
				const auto name = value.substr(0, colon);
				std::uint32_t n = 0;
				const auto digits = colon == std::string::npos ? std::string{} : value.substr(colon + 1);
				const auto [end, error] = std::from_chars(digits.data(), digits.data() + digits.size(), n);
				const bool number = error == std::errc{} && end == digits.data() + digits.size() && n >= 2 && n <= 16;
				if ((name != "repeat" && name != "drop") || !number)
					RenderGraph::Fatal("snapshot cadence", fmt::format("CS_SNAPSHOT_CADENCE={} is not repeat:N or drop:N with N from 2 to 16", value));
				if (!RenderGraph::Engine::Native::Requested()) {
					logger::warn("[Snapshot] CS_SNAPSHOT_CADENCE={}: the cadence test mode runs in native mode only; this run renders once per update", value);
					return parsed;
				}
				parsed.mode = name == "repeat" ? Cadence::Mode::Repeat : Cadence::Mode::Drop;
				parsed.n = n;
				logger::info("[Snapshot] CS_SNAPSHOT_CADENCE={}: {}", value,
					parsed.mode == Cadence::Mode::Repeat ? fmt::format("the render half runs {} times for each game update", n) :
														   fmt::format("the render half runs for one game update in {}", n));
				return parsed;
			}();
			return cadence;
		}

		/** @brief MenuManager's freeze-background test (SE 79938, AE 82075), as Main::DrawFrame asks it after Begin. */
		bool FreezesBackground(RE::UI* a_ui)
		{
			using Fn = bool (*)(RE::UI*);
			static REL::Relocation<Fn> freezes{ REL::RelocationID(79938, 82075) };
			return freezes(a_ui);
		}

		/**
		* @brief The menu states. The open menus come from Util::MenuState's flags on every thread: the loading-screen loop and the movie
		* player capture off the main thread, where the UI's menu map must not be read. The freeze test walks the menu stack, so only
		* the main thread asks it (a_mainThread). The first main-thread capture with a UI adds the flags' sink, if kDataLoaded has not.
		*/
		MenuStates CaptureMenus(bool a_mainThread)
		{
			MenuStates menus{};
			auto* ui = CS_ENGINE_READ(UI, CapturePoint, RE::UI::GetSingleton());
			if (!ui)
				return menus;
			if (a_mainThread)
				Util::MenuState::Watch();
			using Util::MenuState::Menu;
			menus.main = Util::MenuState::Open(Menu::Main);
			menus.loading = Util::MenuState::Open(Menu::Loading);
			menus.map = Util::MenuState::Open(Menu::Map);
			menus.stats = Util::MenuState::Open(Menu::Stats);
			menus.console = Util::MenuState::Open(Menu::Console);
			menus.freezesBackground = a_mainThread && FreezesBackground(ui);
			menus.paused = ui->GameIsPaused();
			menus.open = ui->menuStack.size();
			return menus;
		}

		/**
		* @brief A main-thread frame's kind, as Main's frame (SE 35556 / AE 36555) decides what it draws: a menu that freezes the
		* background first, then the world when the player has 3D (Get3D2, vtable +0x380), else the main menu.
		*/
		FrameKind MainThreadKind(const MenuStates& a_menus, bool a_has3D)
		{
			return a_menus.freezesBackground ? FrameKind::MenuOverWorld : a_has3D ? FrameKind::World : FrameKind::MainMenu;
		}

		/** @brief Holds the publish claim for one build and publish. A second producer at the same time is fatal. */
		struct PublishClaim
		{
			PublishClaim()
			{
				if (g_publishing.test_and_set(std::memory_order_acquire))
					RenderGraph::Fatal("snapshot publication", "two producers published a snapshot at the same time");
			}
			~PublishClaim() { g_publishing.clear(std::memory_order_release); }
			PublishClaim(const PublishClaim&) = delete;
			PublishClaim& operator=(const PublishClaim&) = delete;
		};

		/**
		* @brief The frame driver's engine values. The VL descriptor is made on its first read with the Low preset's default; the engine's
		* ImageSpace setup then sets the INI's quality, and a quality change (SE 100299) sets it again, so it is read every capture.
		*/
		EngineValues CaptureEngineValues()
		{
			EngineValues values{};
			values.taken = true;
			if (const auto* tes = CS_ENGINE_READ(TES, CapturePoint, RE::TES::GetSingleton()))
				values.interior = tes->interiorCell != nullptr;
			static REL::Relocation<const std::byte* (*)()> descriptor{ REL::RelocationID(100297, 107014) };
			if (const auto* vl = descriptor()) {
				values.volumetricLighting = true;
				std::memcpy(values.volumetricLightingSize.data(), vl + 0x30, sizeof(values.volumetricLightingSize));
			}
			return values;
		}

		CameraView CaptureMainCamera()
		{
			CameraView view{};
			if (const auto* camera = RE::Main::WorldRootCamera())
				FrameCamera::Capture(*camera, view);
			return view;
		}

		/** @brief The main camera's sample for the presentation blend: its time, how the camera state places it, and third person's pivot. */
		void CaptureCameraSample(FrameSnapshot& a_snapshot, const FrameSnapshot* a_previous)
		{
			auto& sample = GameCameraAccess::SampleForCapture(a_snapshot);
			sample = {};
			const auto& main = GameCameraAccess::Main(a_snapshot);
			sample.valid = main.valid;
			sample.id = a_snapshot.id;
			sample.timeNs = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
			sample.view = main;
			// A paused update's camera stands elsewhere than the running game's, so it is not blended with.
			const CameraSample* before = a_previous && a_previous->gameRan ? &GameCameraAccess::Sample(*a_previous) : nullptr;
			GameCameraAccess::PreviousSampleForCapture(a_snapshot) = before && before->valid && before->id != a_snapshot.id ? *before : CameraSample{};
			auto* camera = CS_ENGINE_READ(Camera, CapturePoint, RE::PlayerCamera::GetSingleton());
			if (!main.valid || !camera || !camera->currentState)
				return;
			if (camera->IsCurrentState(RE::CameraState::kFirstPerson, RE::CameraState::kFirstPerson)) {
				sample.mode = CameraMode::FirstPerson;
				const auto* first = static_cast<const RE::FirstPersonState*>(camera->currentState.get());
				if (const auto* eye = first->firstPersonCameraObj) {
					sample.firstPersonEye = eye->world.translate;
					sample.hasFirstPersonEye = true;
				}
				return;
			}
			if (!camera->IsCurrentState(RE::CameraState::kThirdPerson, RE::CameraState::kThirdPerson) && !camera->IsCurrentState(RE::CameraState::kMount, RE::CameraState::kMount))
				return;
			const auto* third = static_cast<const RE::ThirdPersonState*>(camera->currentState.get());
			if (third->toggleAnimCam)
				return;
			sample.mode = CameraMode::ThirdPerson;
			if (const auto* anchor = third->thirdPersonCameraObj) {
				const auto target = camera->cameraTarget.get();
				sample.pivot = GameCameraAccess::OrbitPivot(*anchor, target.get());
				sample.hasPivot = true;
			}
		}

		float DistanceSquared(const RE::NiPoint3& a, const RE::NiPoint3& b)
		{
			const float x = a.x - b.x, y = a.y - b.y, z = a.z - b.z;
			return x * x + y * y + z * z;
		}

		/** @brief The core fields, from game data, and the events they imply against the previous snapshot. */
		void FillCore(FrameSnapshot& a_snapshot, const FrameSnapshot* a_previous, Producer& a_game)
		{
			a_snapshot.menus = CaptureMenus(true);
			const auto& menus = a_snapshot.menus;
			a_snapshot.gameRan = !menus.paused && Simulation::InUnpausedPass();
			a_snapshot.gameDelta = !a_snapshot.gameRan ? 0.0f : CS_ENGINE_READ(Timer, CapturePoint, Simulation::FrameSeconds());
			a_snapshot.gameTime = (a_previous ? a_previous->gameTime : 0.0) + a_snapshot.gameDelta;
			if (const auto* calendar = CS_ENGINE_READ(Calendar, CapturePoint, RE::Calendar::GetSingleton()))
				a_snapshot.gameDaysPassed = calendar->GetDaysPassed();
			auto* player = CS_ENGINE_READ(Player, CapturePoint, RE::PlayerCharacter::GetSingleton());
			const bool has3D = player && player->Get3D2();
			const auto* cell = player ? player->GetParentCell() : nullptr;
			const RE::FormID cellId = cell ? cell->GetFormID() : 0;
			const auto* world = cell && !cell->IsInteriorCell() ? cell->GetRuntimeData().worldSpace : nullptr;
			const RE::FormID worldId = world ? world->GetFormID() : 0;
			a_snapshot.interior = cell && cell->IsInteriorCell();
			a_snapshot.worldLoaded = has3D && cell;
			// Both roots' bits are taken before the water update (WaterEffects::Capture), as RenderPlayerView takes them before
			// SetupSunAndSky: the reflection cube's update hides the player's current root and leaves the frame to show it again.
			const auto* firstPersonRoot = player ? player->Get3D1(true) : nullptr;
			a_snapshot.firstPersonShown = firstPersonRoot && !firstPersonRoot->GetFlags().any(RE::NiAVObject::Flag::kHidden);
			const auto* thirdPersonRoot = player ? player->Get3D1(false) : nullptr;
			a_snapshot.thirdPersonShown = thirdPersonRoot && !thirdPersonRoot->GetFlags().any(RE::NiAVObject::Flag::kHidden);
			a_snapshot.kind = MainThreadKind(menus, has3D);
			a_snapshot.loadEpoch = LoadEpoch();
			a_snapshot.engine = CaptureEngineValues();

			// Native: Main::SetupSunAndSky's game half sets the camera's FOV and moves the sky with it, so it runs before the camera is taken.
			if (a_snapshot.kind == FrameKind::World)
				RenderGraph::Engine::Native::WaterEffects::SetupSunAndSky();
			auto& main = GameCameraAccess::MainForCapture(a_snapshot);
			main = CaptureMainCamera();
			CaptureCameraSample(a_snapshot, a_previous);
			a_snapshot.motionInterp = PresentationClock::LatchCapture();

			auto& events = a_snapshot.events;
			events.gameDelta = a_snapshot.gameDelta;
			events.windowSize = PendingWindowSize();
			if (g_loadStartedPending.exchange(false, std::memory_order_acq_rel))
				events.Add(Event::LoadStarted);
			const bool loadEnded = g_loadEndedPending.exchange(false, std::memory_order_acq_rel);
			if (loadEnded)
				events.Add(Event::FirstAfterLoad);
			if (!a_previous)
				return;
			const auto& before = GameCameraAccess::Main(*a_previous);
			// The world map's camera flies and zooms far more than kCutDistance a frame while the map stays open. That is one moving
			// view, not a cut each frame: counted as cuts, every temporal history was made again each frame for as long as it moved.
			// Opening and closing the map still change the camera between two snapshots and count.
			const bool mapStaysOpen = menus.map && a_previous->menus.map;
			if (main.valid && before.valid && !mapStaysOpen) {
				// The view direction is the rotation's first column (Skyrim cameras look down their local X).
				const float turn = main.rotation.entry[0][0] * before.rotation.entry[0][0] + main.rotation.entry[1][0] * before.rotation.entry[1][0] +
				                   main.rotation.entry[2][0] * before.rotation.entry[2][0];
				if (loadEnded || DistanceSquared(main.position, before.position) > kCutDistance * kCutDistance || turn < kCutTurnCos)
					events.Add(Event::CameraCut);
			}
			if (player && has3D) {
				const auto position = player->GetPosition();
				const bool moved = a_game.havePlayer && DistanceSquared(position, a_game.previousPlayer) > kTeleportDistance * kTeleportDistance;
				// Walking into the next exterior cell of the same worldspace is not a teleport: it would reset every history at
				// each border. A jump inside the worldspace still shows as distance.
				const bool sameWorld = worldId != 0 && worldId == a_game.previousWorld;
				const bool cellChanged = a_game.havePlayer && cellId != a_game.previousCell && !sameWorld;
				if (!loadEnded && !events.Has(Event::LoadStarted) && (moved || cellChanged))
					events.Add(Event::Teleport);
				a_game.previousPlayer = position;
				a_game.previousCell = cellId;
				a_game.previousWorld = worldId;
				a_game.havePlayer = true;
			}
		}

		/** @brief One line per load, with the counters since the previous line. */
		void LogStats(const FrameSnapshot& a_snapshot, const char* a_why)
		{
			auto& stats = Counters();
			const auto published = stats.published.exchange(0);
			const auto frameOnly = stats.frameOnly.exchange(0);
			const auto replaced = stats.replaced.exchange(0);
			const auto adopted = stats.adopted.exchange(0);
			const auto repeats = stats.repeats.exchange(0);
			const auto renders = stats.renders.exchange(0);
			const auto shared = stats.blocksShared.exchange(0);
			const auto made = stats.blocksMade.exchange(0);
			const auto ns = stats.captureNs.exchange(0);
			const auto folded = stats.mostFolded.exchange(0);
			logger::info(
				"[Snapshot] {} (load epoch {}, snapshot {}, {}): {} published ({} frame-only: loading screen, movie or outside an update), {} adopted, "
				"{} replaced unadopted (at most {} updates in one), {} render frames, {} repeats; blocks {} shared, {} new; capture {:.1f} us a game snapshot; "
				"{} menu reads before the menu flags were watched (total)",
				a_why, a_snapshot.loadEpoch, a_snapshot.id, FrameKindName(a_snapshot.kind), published, frameOnly, adopted, replaced, folded, renders, repeats,
				shared, made, published > frameOnly ? static_cast<double>(ns) / 1000.0 / static_cast<double>(published - frameOnly) : 0.0,
				Util::MenuState::UnwatchedReads());
			logger::info("{}", Retire::TakeStatsLine());
		}

		/**
		* @brief Main thread, after Main::Update's frame-job wait and the copy group's join (the tick's first callback): the update's
		* game-side end and a routed update's test steps, inside the update.
		*/
		void UpdateEndAtTick()
		{
			auto& game = Game();
			auto snapshot = std::exchange(game.updateEnd, nullptr);
			if (!snapshot)
				return;
			const bool outer = std::exchange(t_inGameUpdate, true);
			for (const auto fn : game.updateEnds)
				fn(*snapshot);
			if (std::exchange(game.stepsAtTick, false))
				Testing::OnGamePresent();
			t_inGameUpdate = outer;
			Retire::LetGo(std::move(snapshot));
		}

		void Publish(std::shared_ptr<FrameSnapshot> a_fresh)
		{
			auto& stats = Counters();
			// What the render side did not adopt hands its events to the fresh one.
			// It was never rendered, so it retires at once (on the main thread; a serving-thread producer hands it to the main thread).
			if (const auto unadopted = Slot().Take()) {
				a_fresh->events.MergeOlder((*unadopted)->events);
				RenderGraph::Engine::Native::RenderThread::Superseded(**unadopted, *a_fresh);
				stats.replaced.fetch_add(1, std::memory_order_relaxed);
				Retire::LetGo(std::move(*unadopted));
			}
			const auto folded = a_fresh->events.gameUpdates;
			Util::AtomicMax(stats.mostFolded, folded);
			// A dropped routed update's events too.
			if (auto dropped = std::move(Game().dropped)) {
				a_fresh->events.MergeOlder(dropped->events);
				RenderGraph::Engine::Native::RenderThread::Superseded(*dropped, *a_fresh);
				stats.replaced.fetch_add(1, std::memory_order_relaxed);
				Retire::LetGo(std::move(dropped));
			}
			a_fresh->published = std::chrono::steady_clock::now();
			StallProbe::OnPublish(std::chrono::duration_cast<std::chrono::nanoseconds>(a_fresh->published.time_since_epoch()).count());
			if (a_fresh->sub == 0)
				MotionTrace::OnPublish(*a_fresh, Game().previousPlayer);
			std::shared_ptr<const FrameSnapshot> published = std::move(a_fresh);
			Retire::LetGo(std::exchange(Game().previous, published));
			Slot().Post(std::make_unique<std::shared_ptr<const FrameSnapshot>>(std::move(published)));
			stats.published.fetch_add(1, std::memory_order_relaxed);
		}

		std::shared_ptr<FrameSnapshot> Build();
		void LogFirst(const FrameSnapshot& a_snapshot);

		/**
		* @brief The cadence test mode (CS_SNAPSHOT_CADENCE=repeat:N|drop:N, native only). How many times the render half runs for
		* the game update that just published: N for repeat, 1 every Nth update and 0 otherwise for drop, else 1. Main thread.
		*/
		std::uint32_t RendersThisUpdate()
		{
			const auto& cadence = CadenceMode();
			auto& game = Game();
			const auto update = game.updates++;
			switch (cadence.mode) {
			case Cadence::Mode::Repeat:
				return cadence.n;
			case Cadence::Mode::Drop:
				return update % cadence.n == 0 ? 1u : 0u;
			default:
				return 1;
			}
		}

		/**
		* @brief Main::Update's call of Main::DrawFrame (SE 35565 +0x5D2, AE 36564 +0xA97): build the snapshot, then either CS's game frame
		* and the render half from its payload (a routed update, native) or the publish and Main::DrawFrame.
		*/
		struct MainUpdate_DrawFrame
		{
			static void thunk(RE::Main* a_main)
			{
				// From here to the frame-job wait the frame's jobs run beside the main thread: game writes post to the main tick.
				const GameThread::BesideJobsScope besideJobs;
				const Trace::Scope traced(Trace::Part::GameHalf);
				auto fresh = [] {
					const Trace::Scope capture(Trace::Part::Capture);
					const StallProbe::Scope probe(StallProbe::CsPart::Capture);
					return Build();
				}();
				// The test steps count game frames: one per update.
				Testing::OnGameUpdate();
				// Graph modes: the render half's game-visible side effects come from the game side (Snapshot/SideEffects.h).
				SideEffects::AfterCapture(*fresh);
				const bool outer = std::exchange(t_inGameUpdate, true);
				const auto renders = RendersThisUpdate();
				namespace Routed = RenderGraph::Engine::Native::RenderThread;
				if (Routed::Routes(*fresh)) {
					RoutedUpdate(a_main, std::move(fresh), renders);
					t_inGameUpdate = outer;
					EndUpdate(Routed::Running());
					return;
				}
				// The render thread stops before the unrouted snapshot is published: it renders the newest publish, and this one has no
				// routed payload. Main::DrawFrame's own park would come after the publish. A menu that freezes its background can open in the
				// same update's UI pump, which runs on the main thread when no frame jobs run (the simulation lane's main-only pass).
				Routed::Park(Routed::ParkReason::DrawFrame);
				Publish(fresh);
				LogFirst(*fresh);
				// A load that starts inside a render (a console coc) ends the update's repeats: the engine's kept scene lists still name
				// the cells it unloaded, and only the next update builds them again.
				const auto epoch = LoadEpoch();
				std::uint32_t rendered = 0;
				{
					const SideEffects::RenderHalfScope scope;
					for (; rendered < renders && LoadEpoch() == epoch; ++rendered) {
						StallProbe::OnLookHop(StallProbe::LookHop::DrawIn, 0.0f, 0.0f, fresh->id);
						g_sealAtPresent = rendered + 1 == renders ? renders : 0;
						{
							const Trace::Scope drawn(Trace::Part::EngineFrame);
							func(a_main);
						}
						g_sealAtPresent = 0;
						StallProbe::OnLookHop(StallProbe::LookHop::DrawOut, 0.0f, 0.0f, fresh->id);
					}
				}
				// The cadence rendered nothing for this update: its game halves run all the same, in the update's copy group. They touch the
				// render side's DCLF state, so the render thread stops first (no Main::DrawFrame parked it).
				if (!rendered) {
					Routed::Park(Routed::ParkReason::UnrenderedUpdate);
					for (const auto fn : Game().unrendered)
						fn(*Game().previous);
				}
				// The update's game side ends here. The seal releases the engine's next writers (stages 5-9);
				// the main thread does not wait for the group. The update's game-side end runs after the frame-job wait (UpdateEndAtTick).
				if (!std::exchange(g_sealedAtPresent, false)) {
					SideEffects::AtSeal(rendered);
					CopyGroup::Seal(rendered);
				}
				Game().updateEnd = Game().previous;
				t_inGameUpdate = outer;
				EndUpdate(false);
			}

			/**
			* @brief A routed update: CS's game frame in place of Main::DrawFrame, the update's game-side end, the game side of the Present
			* point, then the publish with the frame's payload and its renders.
			*/
			static void RoutedUpdate(RE::Main* a_main, std::shared_ptr<FrameSnapshot> a_fresh, std::uint32_t a_renders)
			{
				namespace Routed = RenderGraph::Engine::Native::RenderThread;
				{
					const StallProbe::Scope probe(StallProbe::CsPart::GameFrame);
					const Trace::Scope traced(Trace::Part::GameFrame);
					a_fresh->nativeFrame = Routed::GameFrame(a_main, *a_fresh);
				}
				// The update's game side ends here. The seal releases the engine's next writers (stages 5-9);
				// the main thread publishes and paces meanwhile. The update's game-side end and the test steps run after the frame-job wait (UpdateEndAtTick):
				// they can run engine code (a coc), which must not run beside the group or the engine's lists.
				SideEffects::AtSeal(a_renders);
				CopyGroup::Seal(a_renders);
				Game().updateEnd = a_fresh;
				Game().stepsAtTick = true;
				const bool interfaceInline = static_cast<const Routed::FramePayload*>(a_fresh->nativeFrame.get())->interfaceInline;
				// The cadence test mode's dropped update is never published: its events go to the next one's.
				if (!a_renders) {
					if (Game().dropped)
						Routed::Superseded(*Game().dropped, *a_fresh);
					Retire::LetGo(std::exchange(Game().dropped, std::move(a_fresh)));
					return;
				}
				// This thread renders the update itself when the producer draws the interface (the render thread stops first), and in
				// lockstep, where no render thread runs: the next update starts once this one's render half has ended. Its End runs other
				// plugins' hooks at the timer call in place, on this thread.
				const bool renderHere = interfaceInline || RenderGraph::Mode::Lockstep();
				if (interfaceInline)
					Routed::Park(Routed::ParkReason::Interface);
				else if (!renderHere)
					Routed::RunPresentHooks();  // other plugins' hooks at End's timer call, on this thread where DrawFrame's End runs them
				Routed::RunEndCallHook();
				Publish(a_fresh);
				LogFirst(*a_fresh);
				if (renderHere) {
					const Trace::Scope drawn(Trace::Part::EngineFrame);
					Routed::RenderHalf();
					return;
				}
				// The render thread renders it, and the game thread goes on to the next update.
				Routed::OnPublished();
				// Where the engine would present: other plugins' hooks on the swap chain's Present. After the publish, so a hook that waits
				// delays only the next update.
				RenderGraph::Engine::Native::PluginPresents::RunAtUpdateEnd();
			}

			/** @brief The update's end: the update-rate cap's wait while the render thread renders (a_paced), and the periodic stats lines. */
			static void EndUpdate(bool a_paced)
			{
				if (a_paced)
					PaceGameUpdate();
				const auto updates = ++Game().lineUpdates;
				if (updates % kSideEffectLineUpdates == 0) {
					if (const auto line = SideEffects::TakeStatsLine(); !line.empty())
						logger::info("{}", line);
					if (const auto line = CopyGroup::TakeStatsLine(); !line.empty())
						logger::info("{}", line);
					if (const auto line = RenderGraph::Engine::Native::WaterEffects::TakeStatsLine(); !line.empty())
						logger::info("{}", line);
					if (const auto line = RenderGraph::Engine::Native::RenderThread::TakeStatsLine(); !line.empty())
						logger::info("{}", line);
					if (const auto line = RenderGraph::Engine::Native::PluginPresents::TakeStatsLine(); !line.empty())
						logger::info("{}", line);
				}
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	void RegisterCapture(CaptureFn a_capture)
	{
		Game().captures.push_back(a_capture);
	}

	void RegisterFirstFramesCapture(CaptureFn a_capture)
	{
		Game().firstFrames.push_back(a_capture);
	}

	void RegisterUnrenderedUpdate(UnrenderedFn a_fn)
	{
		Game().unrendered.push_back(a_fn);
	}

	void RegisterUpdateEnd(UpdateEndFn a_fn)
	{
		Game().updateEnds.push_back(a_fn);
	}

	void InstallHooks()
	{
		if (REL::Module::IsVR())
			return;
		stl::write_thunk_call<MainUpdate_DrawFrame>(REL::RelocationID(35565, 36564).address() + Util::VersionedRelocation::Select(0x5D2, 0xA97, 0xAA9));
		// Every update seals a group, with or without DCLF, so its barrier callback goes in with the seal.
		CopyGroup::Install();
		if (!RenderGraph::Engine::MainTick::AddFirst("the update's copy group end", [] { CopyGroup::EndUpdate(); }))
			RenderGraph::Fatal("snapshot lifetimes", "the frame-job wait is not hooked, so the update's copy group would never end");
		// At the frame-job wait, after the AddFirst callbacks: its game-side end and its test steps.
		if (!RenderGraph::Engine::MainTick::Add("the snapshot update's end", [] { UpdateEndAtTick(); }))
			RenderGraph::Fatal("snapshot lifetimes", "the frame-job wait is not hooked, so the update would never end");
		// The engine lane drains once the update's frame jobs are joined, right after Main::DrawFrame: they run beside it (the cell
		// animations, Havok), and an engine object's last release there would race them.
		if (!RenderGraph::Engine::MainTick::AddIdle("the snapshot retire queue's engine lane", [] { Retire::DrainEngine(); }))
			RenderGraph::Fatal("snapshot lifetimes", "the frame-job wait is not hooked, so engine references would never be let go");
		SideEffects::InstallHooks();
		// Before every other main-tick callback, where the post-render list's jobs ended before.
		if (SideEffects::Installed() && !RenderGraph::Engine::MainTick::AddFirst("the post-render list's main-thread jobs", [] { SideEffects::AtFrameJobsJoined(); }))
			RenderGraph::Fatal("snapshot side effects", "the frame-job wait is not hooked, so the sky, shared particle and grass jobs would never run");
		FaceTint::InstallHooks();
		RegisterCapture(&PrecipitationOcclusion::Capture);
		RenderGraph::Engine::Native::WaterEffects::InstallHooks();
		RenderGraph::Engine::Native::Scene::InstallHooks();
		RenderGraph::Engine::Native::RenderThread::InstallHooks();
		(void)CadenceMode();
		logger::info("[Snapshot] frame snapshots: published at Main::Update's call of Main::DrawFrame, adopted at Renderer::Begin");
	}

	namespace
	{
		/** @brief Builds the next game update's snapshot, unpublished: Building() returns it from here on. */
		std::shared_ptr<FrameSnapshot> Build()
		{
			ZoneScopedN("CS.Snapshot.Capture");
			// HDT-SMP's read window, open since the temp effects call, ends here: its bone writes are done.
			Simulation::Publication::CaptureBegins();
			Simulation::Lane::CaptureBegins();
			const PublishClaim claim;
			// Engine reads from here on are captures, not live reads.
			const EngineReads::CaptureScope scope;
			const auto start = std::chrono::steady_clock::now();
			auto& game = Game();
			const FrameSnapshot* previous = game.previous.get();
			auto fresh = std::make_shared<FrameSnapshot>();
			fresh->id = game.nextId++;
			// The newest sealed simulation step, with the main thread's records (the player's 3D update of the last pass).
			fresh->sim = Simulation::Publication::Take();
			{
				const StallProbe::SlowScope slow("capture: core fields");
				FillCore(*fresh, previous, game);
			}
			// The stall probe's latency chain: the update's camera is taken.
			if (StallProbe::On())
				StallProbe::OnCapture(fresh->id, GameCameraAccess::Main(*fresh).rotation);
			// Native: the update's UI stream, set once its DrawInterface finished it (Snapshot/UiCommandStream.h).
			static const bool native = RenderGraph::Engine::Native::Requested();
			if (native)
				fresh->ui = std::make_shared<const UiCommandStream>();
			Builder builder(*fresh, previous);
			// The core block first: feature captures may read it through Builder::Built().
			{
				const StallProbe::SlowScope slow("capture: core block");
				CaptureCore(builder);
			}
			// Native: RenderWaterEffects' game half, before the feature captures read what the water update sets (the underwater state and
			// effects, the water shader's globals).
			{
				const StallProbe::SlowScope slow("capture: water effects");
				RenderGraph::Engine::Native::WaterEffects::Capture(*fresh);
			}
			for (const auto capture : game.captures) {
				const StallProbe::SlowScope slow("capture: feature", reinterpret_cast<const void*>(capture));
				capture(builder);
			}
			auto& stats = Counters();
			stats.blocksShared.fetch_add(builder.shared, std::memory_order_relaxed);
			stats.blocksMade.fetch_add(builder.made, std::memory_order_relaxed);
			stats.captureNs.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count()),
				std::memory_order_relaxed);
			g_lastGameId.store(fresh->id, std::memory_order_release);
			Retire::LetGo(std::exchange(game.building, fresh));
			return fresh;
		}

		void LogFirst(const FrameSnapshot& a_snapshot)
		{
			if (a_snapshot.id == 1 || a_snapshot.events.Has(Event::FirstAfterLoad))
				LogStats(a_snapshot, a_snapshot.id == 1 ? "first snapshot" : "load ended");
		}
	}

	void CaptureFrame(FrameSource a_source)
	{
		ZoneScopedN("CS.Snapshot.CaptureFrame");
		const PublishClaim claim;
		const EngineReads::CaptureScope scope;
		auto& game = Game();
		const FrameSnapshot* previous = game.previous.get();
		// The last snapshot's world data, shared by pointer: blocks, cameras, game time.
		auto fresh = previous ? std::make_shared<FrameSnapshot>(*previous) : std::make_shared<FrameSnapshot>();
		fresh->sub = previous ? previous->sub + 1 : 1;
		fresh->gameDelta = 0.0f;
		fresh->events = {};
		fresh->events.gameUpdates = 0;
		fresh->loadEpoch = LoadEpoch();
		fresh->menus = CaptureMenus(a_source == FrameSource::MainThread);
		fresh->gameRan = fresh->gameRan && !fresh->menus.paused;
		fresh->motionInterp = PresentationClock::LatchCapture();
		switch (a_source) {
		case FrameSource::MainThread:
			{
				auto* player = CS_ENGINE_READ(Player, CapturePoint, RE::PlayerCharacter::GetSingleton());
				const bool has3D = player && player->Get3D2();
				fresh->worldLoaded = has3D && player->GetParentCell();
				fresh->kind = MainThreadKind(fresh->menus, has3D);
				fresh->engine = CaptureEngineValues();
				break;
			}
		case FrameSource::LoadingScreen:
			fresh->kind = FrameKind::Loading;
			break;
		case FrameSource::Movie:
			fresh->kind = FrameKind::Movie;
			break;
		}
		// A game update's snapshots have an id, and those after it keep its blocks.
		if (fresh->id == 0 && a_source != FrameSource::Movie) {
			Builder builder(*fresh, previous);
			for (const auto capture : game.firstFrames)
				capture(builder);
		}
		// Native: the frame's UI stream, set once its DrawInterface finished it. Never the copied snapshot's holder.
		static const bool native = RenderGraph::Engine::Native::Requested();
		fresh->ui = native ? std::make_shared<const UiCommandStream>() : nullptr;
		fresh->nativeFrame = nullptr;
		if (g_loadStartedPending.exchange(false, std::memory_order_acq_rel))
			fresh->events.Add(Event::LoadStarted);
		fresh->events.windowSize = PendingWindowSize();
		Counters().frameOnly.fetch_add(1, std::memory_order_relaxed);
		Publish(std::move(fresh));
	}

	void Adopt()
	{
		// Begin runs inside Renderer::Lock, or on native's render thread, which the other producers park before they begin. So adoptions
		// never overlap. The render owner reads what this sets.
		auto& side = RenderSide();
		auto& stats = Counters();
		// The cadence test mode's repeat on the render thread: a routed snapshot renders N times before a newer one is taken.
		const bool hold = CadenceMode().mode == Cadence::Mode::Repeat && side.current && side.current->nativeFrame &&
		                  RenderGraph::Engine::Native::RenderThread::OnRenderThread() && side.render.rendersOfSnapshot < CadenceMode().n;
		const auto now = std::chrono::steady_clock::now();
		const auto lastRendered = side.render.frame;
		side.render.delta = side.lastAdopt.time_since_epoch().count() ? std::chrono::duration<float>(now - side.lastAdopt).count() : 0.0f;
		side.lastAdopt = now;
		side.render.frame = RenderGraph::FrameClock::BeginFrame();
		stats.renders.fetch_add(1, std::memory_order_relaxed);
		Retire::DrainRender();
		if (auto taken = hold ? nullptr : Slot().Take()) {
			// The snapshot rendered last never renders again: it retires once the GPU finished its last frame.
			Retire::RenderedSnapshot(std::exchange(side.current, std::move(*taken)), lastRendered);
			side.render.repeat = false;
			side.render.rendersOfSnapshot = 1;
			++side.render.adoptions;
			g_currentId.store(side.current->id, std::memory_order_release);
			stats.adopted.fetch_add(1, std::memory_order_relaxed);
			return;
		}
		side.render.repeat = side.current != nullptr;
		++side.render.rendersOfSnapshot;
		if (side.render.repeat)
			stats.repeats.fetch_add(1, std::memory_order_relaxed);
	}

	namespace
	{
		/** @brief Logs a call site that read Current() off the running render thread, once a site. */
		void NoteOffThreadCurrent(const std::source_location& a_where)
		{
			static std::mutex lock;
			static std::vector<std::pair<const char*, std::uint32_t>> seen;
			{
				std::scoped_lock guard(lock);
				const std::pair<const char*, std::uint32_t> site{ a_where.file_name(), a_where.line() };
				// By the file name's text: the same name may have two addresses in a build without string pooling.
				if (std::ranges::any_of(seen, [&](const auto& a_seen) { return std::string_view(a_seen.first) == site.first && a_seen.second == site.second; }))
					return;
				seen.push_back(site);
			}
			logger::error("[Snapshot] Current() read off the render thread while it renders, a race with its adoption: {}:{} ({})", a_where.file_name(),
				a_where.line(), a_where.function_name());
		}
	}

	const std::shared_ptr<const FrameSnapshot>& Current(std::source_location a_where)
	{
		if (RenderGraph::Engine::Native::RenderThread::Running() && !RenderGraph::Engine::Native::RenderThread::OnRenderThread()) [[unlikely]]
			NoteOffThreadCurrent(a_where);
		return RenderSide().current;
	}

	std::uint64_t CurrentId()
	{
		return g_currentId.load(std::memory_order_acquire);
	}

	const std::shared_ptr<const FrameSnapshot>& Building()
	{
		return Game().building;
	}

	const RenderIdentity& Render()
	{
		return RenderSide().render;
	}

	float VisualDelta()
	{
		const auto& side = RenderSide();
		return side.current && !side.current->menus.paused ? side.render.delta : 0.0f;
	}

	void SealBeforePresent()
	{
		if (!g_sealAtPresent || g_sealedAtPresent || !t_inGameUpdate || !::FrameAnchors::IsMainThread())
			return;
		g_sealedAtPresent = true;
		const auto renders = std::exchange(g_sealAtPresent, 0u);
		SideEffects::AtSeal(renders);
		CopyGroup::Seal(renders);
	}

	void ReleaseWritersInRender(std::uint32_t a_last)
	{
		if (RenderGraph::Engine::Native::Active() || !g_sealAtPresent || g_sealedAtPresent || !t_inGameUpdate || !::FrameAnchors::IsMainThread())
			return;
		SideEffects::ReleaseWriters(a_last);
	}

	bool InGameUpdate()
	{
		return t_inGameUpdate;
	}

	float GameStep()
	{
		const auto& side = RenderSide();
		return side.current && !side.render.repeat ? side.current->events.gameDelta : 0.0f;
	}

	bool HistoryBreak()
	{
		const auto& side = RenderSide();
		if (!RenderGraph::Engine::DrivesFrame() || !side.current || side.render.repeat)
			return false;
		const auto& events = side.current->events;
		return events.Has(Event::CameraCut) || events.Has(Event::Teleport) || events.Has(Event::LoadStarted) || events.Has(Event::FirstAfterLoad);
	}

	void NoteWindowResize(std::uint32_t a_width, std::uint32_t a_height)
	{
		g_windowSize.store(std::uint64_t(a_width) | (std::uint64_t(a_height) << 32), std::memory_order_release);
		g_windowSizeSerial.fetch_add(1, std::memory_order_acq_rel);
	}

	bool WindowResizeToApply(std::uint32_t& a_width, std::uint32_t& a_height)
	{
		auto& side = RenderSide();
		if (!side.current)
			return false;
		const auto& size = side.current->events.windowSize;
		if (size.serial <= side.windowSizeServed)
			return false;
		side.windowSizeServed = size.serial;
		a_width = size.width;
		a_height = size.height;
		return true;
	}

	std::uint64_t LastGameId()
	{
		return g_lastGameId.load(std::memory_order_acquire);
	}

	namespace
	{
		/**
		* CS_TEST_UPDATE_JITTER = "<min ms>,<max ms>[,<spike %>,<spike ms>]": each game update waits a random time in [min, max] after
		* the cap's wait, or, with the given chance, the spike's time instead. The cap's next slot stays put, so an interval is the
		* period plus this wait less the last one. Uneven update intervals, as a busy CPU gives them, for tests
		* of the presentation blend.
		*/
		struct UpdateJitter
		{
			bool on = false;
			float minMs = 0.0f, maxMs = 0.0f, spikeChance = 0.0f, spikeMs = 0.0f;
		};

		const UpdateJitter& TestUpdateJitter()
		{
			static const UpdateJitter jitter = [] {
				UpdateJitter j;
				const auto value = Switches::Value("CS_TEST_UPDATE_JITTER");
				float parts[4]{};
				int count = 0;
				for (std::size_t at = 0; at <= value.size() && count < 4;) {
					const auto end = (std::min)(value.find(',', at), value.size());
					parts[count++] = std::strtof(value.substr(at, end - at).c_str(), nullptr);
					at = end + 1;
				}
				if (value.empty() || count < 2 || parts[1] < parts[0] || parts[0] < 0.0f)
					return j;
				j = { true, parts[0], parts[1], std::clamp(parts[2], 0.0f, 100.0f) / 100.0f, (std::max)(parts[3], 0.0f) };
				logger::info("[Snapshot] CS_TEST_UPDATE_JITTER: each update waits {}-{} ms, {:.0f}% of them {} ms", j.minMs, j.maxMs, j.spikeChance * 100.0f, j.spikeMs);
				return j;
			}();
			return jitter;
		}

		void WaitTestJitter()
		{
			const auto& jitter = TestUpdateJitter();
			if (!jitter.on)
				return;
			thread_local std::uint64_t state = 0x9E3779B97F4A7C15ull;
			const auto next = [] {
				state ^= state << 13;
				state ^= state >> 7;
				state ^= state << 17;
				return static_cast<float>(state >> 40) / static_cast<float>(1ull << 24);
			};
			const float ms = next() < jitter.spikeChance ? jitter.spikeMs : jitter.minMs + (jitter.maxMs - jitter.minMs) * next();
			const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(static_cast<std::int64_t>(ms * 1000.0f));
			// A spin: a sleep's granularity would round the short waits.
			while (std::chrono::steady_clock::now() < until)
				_mm_pause();
		}
	}

	void PaceGameUpdate()
	{
		// After the cap's wait, so the cap's slots do not absorb it.
		struct JitterAfter
		{
			~JitterAfter() { WaitTestJitter(); }
		} jitterAfter;
		using clock = std::chrono::steady_clock;
		static clock::time_point next{};
		const auto cap = globals::state->updateRateCap.load(std::memory_order_relaxed);
		const auto now = clock::now();
		if (!cap) {
			next = {};
			return;
		}
		const auto period = std::chrono::duration_cast<clock::duration>(std::chrono::duration<double>(1.0 / static_cast<double>(cap)));
		// The first update, or one that fell a whole slot behind, starts the slots again rather than catching up in a burst.
		if (next == clock::time_point{} || now > next + period)
			next = now;
		if (now < next) {
			ZoneScopedN("CS.Snapshot.UpdateRateWait");
			const StallProbe::Scope probe(StallProbe::CsPart::PaceWait);
			const Trace::Scope traced(Trace::Part::RateCap);
			static const HANDLE timer = [] {
				const HANDLE made = ::CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
				if (!made)
					RenderGraph::Fatal("snapshot publication", fmt::format("the update-rate cap's timer could not be made (error {})", ::GetLastError()));
				return made;
			}();
			// Relative due time in 100 ns units.
			LARGE_INTEGER due{};
			due.QuadPart = -(std::max<LONGLONG>)(1, std::chrono::duration_cast<std::chrono::nanoseconds>(next - now).count() / 100);
			// The lane tail's Havok step may start while the main thread sleeps here (async Havok).
			Simulation::Physics::IdleBegin();
			const bool waited = ::SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE) && ::WaitForSingleObject(timer, INFINITE) == WAIT_OBJECT_0;
			Simulation::Physics::IdleEnd();
			if (!waited)
				RenderGraph::Fatal("snapshot publication", fmt::format("the update-rate cap's wait failed (error {})", ::GetLastError()));
			const auto wait = clock::now() - now;
			RenderGraph::Engine::Native::RenderThread::CountWait(RenderGraph::Engine::Native::RenderThread::Wait::UpdateCap, wait);
			MotionTrace::OnPaced(wait);
		}
		next += period;
	}

	void OnLoadingScreen(bool a_active)
	{
		if (a_active) {
			Holders::Begin(Holders::Scope::Load);
			g_loadStartedPending.store(true, std::memory_order_release);
		} else {
			Holders::End(Holders::Scope::Load);
			g_loadEndedPending.store(true, std::memory_order_release);
		}
	}

	std::uint64_t LoadEpoch()
	{
		// The holder table's load epoch is odd while a load is open; this counts the loads begun.
		return (Holders::Epoch(Holders::Scope::Load) + 1) / 2;
	}
}
