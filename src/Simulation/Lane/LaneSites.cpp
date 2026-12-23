// The simulation lane's hooks in Main::Update and the frame jobs, the frame-job wait's sync point callback, the shader timers'
// callback, and the install: the call sites by runtime, their checks and the order they go in.

#include "Simulation/Lane/Lane.h"
#include "Simulation/Lane/LaneInternal.h"
#include "Simulation/Lane/Physics.h"

#include "Features/CameraLatencyFix/UpdateChain.h"
#include "EnginePorts/CodeCheck.h"
#include "EnginePorts/MainTick.h"
#include "RenderGraph/Fatal.h"
#include "Scheduling/EngineTrace.h"
#include "Testing/Testing.h"
#include "Utils/FrameTiming.h"
#include "Utils/Runtime.h"
#include "Utils/Switches.h"
#include "Utils/VersionedRelocation.h"

#include <array>
#include <atomic>
#include <chrono>

namespace Simulation::Lane
{
	using namespace detail;

	namespace detail
	{
		namespace Trace = Scheduling::EngineTrace;

		/** @brief What the LaneCall and LaneCallDelta sites call, for the capture's timeline. */
		constexpr std::array kCallNames{ "start the frame jobs", "tree manager", "wait for list 1 (job event 0x18)", "projectiles", "hazards", "magic casters", "ImageSpace block",
			"screen splatter", "grid update", "pending projectiles", "temp node roots", "process lists", "AE queue 1", "AE queue 2", "AE queue 3", "AE queue 4", "AE queue 5" };
		constexpr std::array kDeltaCallNames{ "interface effects", "temp effects" };

		/** @brief A call or jump site: SE function id and offset, AE function id and offset (the same on AE 1.6.1170 and 1.7.104). */
		std::uintptr_t At(int a_seFn, std::ptrdiff_t a_seOff, int a_aeFn, std::ptrdiff_t a_aeOff)
		{
			return REL::Module::IsAE() ? REL::ID(a_aeFn).address() + a_aeOff : REL::ID(a_seFn).address() + a_seOff;
		}

		/** @brief A site in Main::Update (SE 35565, AE 36564) by its SE, AE 1.6.1170 and AE 1.7.104 offsets. */
		std::uintptr_t InMainUpdate(std::ptrdiff_t a_se, std::ptrdiff_t a_ae, std::ptrdiff_t a_ae17)
		{
			return REL::RelocationID(35565, 36564).address() + Util::VersionedRelocation::Select(a_se, a_ae, a_ae17);
		}
	}

	namespace
	{
		/**
		* @brief A lane site's check before its thunk goes in. A call may go to the engine or to another plugin's hook, which the thunk
		* calls through (CodeCheck::RequireChainedCall). A jump's thunk takes whatever target it holds.
		*/
		void Opcode(std::uintptr_t a_site, std::uint8_t a_op, const char* a_name)
		{
			if (a_op == 0xE8)
				RenderGraph::Engine::CodeCheck::RequireChainedCall("simulation lane", a_name, a_site);
			else
				RenderGraph::Engine::CodeCheck::RequireOpcode("simulation lane", a_name, a_site, a_op);
		}

		// ---- Main::Update's call sites ----

		/** @brief SE 35565 +0x281 / AE 36564 +0x29A: the dynamic lists' clear, the first call of an unpaused pass. */
		struct ClearLists
		{
			static void thunk()
			{
				BeginPass();
				if (g_mainOnly)
					return;
				// A lane pass: the last step's tail joined, and the stage events reset if this pass's start kept them for it.
				Tail::JoinAndReset(Tail::JoinReason::LanePass);
				// Nothing runs beside the main thread until the frame jobs start: the idle callbacks run here, so the tick does
				// not wait for this pass's fresh tail to run them.
				RenderGraph::Engine::MainTick::RunIdle();
				// An overlapped step runs no Poll controls job: the input is polled here, unless Camera Latency Fix's early poll does it.
				if (g_overlapPass && !CameraLatency::UpdateChain::Installed()) {
					using Poll = void (*)(RE::BSInputDeviceManager*, float);
					static const auto poll = Fn<Poll>(67315, 68617);
					if (auto* manager = RE::BSInputDeviceManager::GetSingleton())
						poll(manager, *g_realDelta);
				}
				// The player's main iteration first, with the main iteration's delta, before any frame job reads it.
				const auto playerBegin = std::chrono::steady_clock::now();
				Physics::FrontBegin();
				{
					const Trace::Scope traced(Trace::Part::Player, "Main::UpdatePlayer");
					UpdatePlayerOriginal(g_pass.main);
					CameraLatency::UpdateChain::PollIfPlayerDidNot(*g_realDelta);
				}
				const auto moveBegin = std::chrono::steady_clock::now();
				{
					const Trace::Scope traced(Trace::Part::Player, "player movement and animation");
					PlayerMovementAndAnimation();
				}
				Physics::FrontEnd();
				g_pass.playerMs = std::chrono::duration<double, std::milli>(moveBegin - playerBegin).count();
				g_pass.moveAnimMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - moveBegin).count();
				EnterLaneTime();
				func();
			}
			static void UpdatePlayerOriginal(RE::Main* a_main);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/**
		* @brief SE 35565 +0x28E / AE 36564 +0x2A7: Main::UpdatePlayer (SE 35578 / AE 36581), the first call of both a running and a paused
		* pass after the engine chose between them.
		*/
		struct UpdatePlayer
		{
			static void thunk(RE::Main* a_main)
			{
				if (!g_pass.active) {
					// A paused pass runs Papyrus, the task queues and the garbage collector inline, which needs the engine to itself.
					Tail::JoinAndReset(Tail::JoinReason::Special);
					const Trace::Scope traced(Trace::Part::Player, "Main::UpdatePlayer");
					func(a_main);
					return;
				}
				if (g_pass.lane)
					return;  // it ran before the frame jobs
				// A main-only pass: no Poll controls job runs, so the input is polled here unless the early poll does it.
				if (!CameraLatency::UpdateChain::Installed()) {
					using Poll = void (*)(RE::BSInputDeviceManager*, float);
					static const auto poll = Fn<Poll>(67315, 68617);
					if (auto* manager = RE::BSInputDeviceManager::GetSingleton())
						poll(manager, *g_realDelta);
				}
				// The player phase does not run beside the tail's Havok step, and the step waits for it.
				Physics::FrontBegin();
				{
					const Trace::Scope traced(Trace::Part::Player, "Main::UpdatePlayer");
					func(a_main);
					CameraLatency::UpdateChain::PollIfPlayerDidNot(*g_realDelta);
				}
				{
					const Trace::Scope traced(Trace::Part::Player, "player movement and animation");
					PlayerMovementAndAnimation();
				}
				Physics::FrontEnd();
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		void ClearLists::UpdatePlayerOriginal(RE::Main* a_main)
		{
			UpdatePlayer::func(a_main);
		}

		/** @brief SE 35565 +0x5E3 / AE 36564 +0xAA8: UpdateTimeManager. In an unpaused pass it runs after the frame-job wait (the lane's jobs read the delta). */
		struct TimeManager
		{
			static void thunk(RE::Main* a_main)
			{
				// The watch: the frame-job wait follows at once. Only a lane pass's wait has the lane's jobs beside it.
				if (g_watch.armed && g_pass.active && g_pass.lane && !g_overlapPass) {
					g_watch.windows.fetch_add(1, std::memory_order_relaxed);
					g_watch.window.store(true, std::memory_order_release);
				}
				g_pass.jobWaitBegin = std::chrono::steady_clock::now();
				if (g_pass.active)
					return;
				func(a_main);
				g_pass.jobWaitBegin = std::chrono::steady_clock::now();
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief A lane call site with integer arguments: skipped on a main-only pass. Main thread. */
		template <int N>
		struct LaneCall
		{
			static std::uintptr_t thunk(std::uintptr_t a, std::uintptr_t b, std::uintptr_t c, std::uintptr_t d)
			{
				if (g_mainOnly) {
					g_skips.fetch_add(1, std::memory_order_relaxed);
					return 0;
				}
				static_assert(N < kCallNames.size());
				const Trace::Scope traced(Trace::Part::EngineCall, kCallNames[N]);
				return func(a, b, c, d);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief A lane call site whose second argument is the delta in XMM1. */
		template <int N>
		struct LaneCallDelta
		{
			static void thunk(void* a_this, float a_delta)
			{
				// The temp effects' call (SE +0x53C / AE +0x8E6): HDT-SMP's read window opens here, for its bone writes at +0x9DC, until the capture.
				if constexpr (N == 1)
					Tail::OpenWindow(Tail::WindowSite::TempEffects);
				if (g_mainOnly) {
					g_skips.fetch_add(1, std::memory_order_relaxed);
					return;
				}
				const Trace::Scope traced(Trace::Part::EngineCall, kDeltaCallNames[N]);
				func(a_this, a_delta);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief AE 36564 +0x325: the menu test that gates the ImageSpace block; "open" on a main-only pass skips the block. */
		struct ImageSpaceGate
		{
			static bool thunk(void* a_ui, void* a_name)
			{
				if (g_mainOnly)
					return true;
				return func(a_ui, a_name);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief A player part inside the frame jobs: skipped while the main thread runs it. Job threads. */
		template <int N>
		struct PlayerInChain
		{
			static std::uintptr_t thunk(std::uintptr_t a, std::uintptr_t b, std::uintptr_t c, std::uintptr_t d)
			{
				if (g_chainDecoupled.load(std::memory_order_acquire)) {
					g_chainSkips.fetch_add(1, std::memory_order_relaxed);
					return 0;
				}
				return func(a, b, c, d);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief SE 39446 / AE 40522 +0xA1: the player 3D update's wait for stage 7, which the inline call must not wait for. */
		struct Player3DWait
		{
			static void thunk(std::uint32_t a_set, std::uint32_t a_event)
			{
				if (t_inline3D)
					return;
				func(a_set, a_event);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// The shader timers' callback (SE 527658 / AE 414570): Main::GetShaderTimerValue. Its deltas (timers 1 and 3) are the main
		// iteration's on a lane pass, so the wind timer and the shaders step once per pass by the pass's time.
		using ShaderTimerFn = float (*)(std::int32_t, bool);
		ShaderTimerFn g_shaderTimer = nullptr;
		float ShaderTimer(std::int32_t a_index, bool a_menu)
		{
			float value = g_shaderTimer(a_index, a_menu);
			if ((a_index == 1 || a_index == 3) && g_pass.active && g_pass.lane) {
				if (value == *g_delta)
					value = g_pass.mainGame;
				else if (value == *g_realDelta)
					value = g_pass.mainReal;
			}
			return value;
		}

		/** @brief After the frame-job wait, first: the player's 3D, the time manager, and the sync point. Main thread. */
		void AtFrameJobsJoined()
		{
			if (!Tail::g_outstanding.load(std::memory_order_acquire))
				g_watch.window.store(false, std::memory_order_release);
			if (!g_pass.active)
				return;
			// The watch arms once the game has run a while: every engine and host thread exists by then.
			if (g_watch.on && !g_watch.armed && g_totalPasses.load(std::memory_order_relaxed) >= 2000)
				ArmDeltaWatch();
			if (g_pass.lane)
				LeaveLaneTime();
			// A rider's 3D follows its mount's, which the tail's world pass updates: join first.
			if (Tail::g_outstanding.load(std::memory_order_acquire)) {
				if (auto* player = RE::PlayerCharacter::GetSingleton(); player && player->IsOnMount()) {
					Tail::g_stats.mountedJoins.fetch_add(1, std::memory_order_relaxed);
					Tail::Join(Tail::JoinReason::Other);
				}
			}
			{
				const Trace::Scope traced(Trace::Part::Player, "player 3D");
				Player3D();
			}
			// Without the engine's frame-time smoothing: it drops the longest of the last samples, and the passes alternate
			// short main-only passes with longer lane passes, so the smoothed deltas would sum to less than the wall clock.
			auto* smoothing = reinterpret_cast<std::uint8_t*>(REL::RelocationID(508788, 380751).address());
			const auto userSmoothing = *smoothing;
			*smoothing = 0;
			TimeManager::func(g_pass.main);
			*smoothing = userSmoothing;
			auto& w = g_window;
			const auto now = std::chrono::steady_clock::now();
			Trace::PassEnds();
			const double passMs = std::chrono::duration<double, std::milli>(now - g_pass.begin).count();
			(g_pass.lane ? w.lanePassMs : w.mainPassMs) += passMs;
			(g_pass.lane ? w.laneCpuMs : w.mainCpuMs) += FrameTiming::ThreadCpuMs(FrameTiming::Thread::Main) - g_pass.cpuAtBegin;
			// The present's wait is the main thread's only where it presents (guest, d3d11).
			if (FrameTiming::SameThread(FrameTiming::Thread::Main, FrameTiming::Thread::Render))
				(g_pass.lane ? w.lanePresentMs : w.mainPresentMs) += FrameTiming::TotalWaitMs() - g_pass.waitAtBegin;
			if (g_pass.jobWaitBegin.time_since_epoch().count() != 0)
				(g_pass.lane ? w.laneJobWaitMs : w.mainJobWaitMs) += std::chrono::duration<double, std::milli>(now - g_pass.jobWaitBegin).count();
			w.lanePlayerMs += g_pass.playerMs;
			w.laneMoveAnimMs += g_pass.moveAnimMs;
			w.longestMs = (std::max)(w.longestMs, passMs);
			++w.passes;
			w.mainReal += g_pass.mainReal;
			g_totalPasses.fetch_add(1, std::memory_order_relaxed);
			FrameTiming::OnMainPass(g_pass.lane);
			if (g_pass.lane) {
				++w.lanePasses;
				// The step's controllers (list 4) are done. An overlapped step's run in the tail: its join says so.
				if (!Tail::g_step.load(std::memory_order_acquire))
					TexturesWritten();
				w.laneGame += g_pass.laneGame;
				w.laneReal += g_pass.laneReal;
				g_totalLane.fetch_add(1, std::memory_order_relaxed);
				// The sync point, unless the step's tail still runs: then its join is.
				if (!Tail::g_outstanding.load(std::memory_order_acquire))
					Simulation::detail::SyncPoint(g_pass.laneGame, g_pass.laneReal);
			} else {
				++w.mainOnly;
				g_totalMainOnly.fetch_add(1, std::memory_order_relaxed);
				if (Tail::g_outstanding.load(std::memory_order_acquire))
					Tail::g_stats.passesBeside.fetch_add(1, std::memory_order_relaxed);
			}
			g_pass.active = false;
			g_mainOnly = false;
			// The tail's jobs skip the player's parts until the join.
			if (!Tail::g_outstanding.load(std::memory_order_acquire))
				g_chainDecoupled.store(false, std::memory_order_release);
			LogWindow();
		}
	}

	namespace detail::FootIk
	{
		namespace
		{
			/** @brief The Player animation job's clear (SE 38099 / AE 39055 +0xB). The player's flag is kept: its animation ran on the main thread. Job thread. */
			struct Clear
			{
				static void thunk(void* a_db)
				{
					if (!g_chainDecoupled.load(std::memory_order_acquire)) {
						func(a_db);
						return;
					}
					auto* flag = PlayerFlag();
					const std::uint8_t kept = flag ? *flag : 0;
					func(a_db);
					if (flag)
						*flag = kept;
				}
				static inline REL::Relocation<decltype(thunk)> func;
			};
		}
	}

#if !defined(CS_RELEASE_PROFILE)
	/**
	* @brief CS_TEST_CHAIN_HOOK=1: a stand-in for another plugin's call-site hooks, written before the lane's own. It hooks Main::Update's
	* stage reset call (around the lane's detour on the reset function, as .NET Script Framework's frame event does) and its temp
	* effects call (a lane site, which the lane's thunk must call through) and counts its calls. Test builds only.
	*/
	namespace ChainTest
	{
		std::atomic<std::uint64_t> g_resets{ 0 }, g_tempEffects{ 0 };

		struct StageReset
		{
			static void thunk(void* a_stages)
			{
				g_resets.fetch_add(1, std::memory_order_relaxed);
				func(a_stages);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct TempEffects
		{
			static void thunk(void* a_this, float a_delta)
			{
				g_tempEffects.fetch_add(1, std::memory_order_relaxed);
				func(a_this, a_delta);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		void Install()
		{
			if (!Switches::On("CS_TEST_CHAIN_HOOK"))
				return;
			const auto mainUpdate = REL::RelocationID(35565, 36564).address();
			stl::write_thunk_call<StageReset>(mainUpdate + REL::Relocate(0x1E, 0x3E));
			stl::write_thunk_call<TempEffects>(InMainUpdate(0x53C, 0x8E6, 0x8F8));
			logger::info("[Lane] chain test: test hooks on Main::Update's stage reset and temp effects calls, before the lane's");
			::Testing::RegisterExitReport([] {
				logger::info("[Lane] chain test: the stage reset hook ran {} times, the temp effects hook {} times; lane totals: {} passes, {} lane steps, {} main-only",
					g_resets.load(), g_tempEffects.load(), g_totalPasses.load(), g_totalLane.load(), g_totalMainOnly.load());
			});
		}
	}
#endif

	void Install()
	{
		g_frameAnimTime = reinterpret_cast<float*>(REL::RelocationID(516940, 403447).address());
		g_complex = reinterpret_cast<std::uint32_t*>(REL::RelocationID(516932, 403438).address());
		SetRate(GetRate());
		// The sites, struct offsets and job lists were compared on every runtime.
		if (!Util::Runtime::In(Util::Runtime::kAll))
			RenderGraph::Fatal("simulation lane", fmt::format("it was checked on {}, and this game is {}", Util::Runtime::Names(Util::Runtime::kAll), REL::Module::get().version().string()));
#if !defined(CS_RELEASE_PROFILE)
		ChainTest::Install();
#endif

		struct Site
		{
			std::uintptr_t at;
			std::uint8_t op;
			const char* name;
		};
		const bool ae = REL::Module::IsAE();
		// Main::Update: SE 35565, AE 36564.
		const auto mu = [](std::ptrdiff_t a_se, std::ptrdiff_t a_ae, std::ptrdiff_t a_ae17) { return InMainUpdate(a_se, a_ae, a_ae17); };
		const Site clear{ mu(0x281, 0x29A, 0x29A), 0xE8, "the dynamic lists' clear" };
		const Site start{ mu(0x286, 0x29F, 0x29F), 0xE8, "StartFrameJobs" };
		const Site player{ mu(0x28E, 0x2A7, 0x2A7), 0xE8, "Main::UpdatePlayer" };
		const Site trees{ mu(0x2BB, 0x2D6, 0x2E9), 0xE8, "BSTreeManager" };
		const Site w1{ mu(0x2CC, 0x2E7, 0x2FA), 0xE8, "WaitForJobTask(0, 0x18)" };
		const Site projectiles{ mu(0x2D8, 0x2F3, 0x306), 0xE8, "the projectile update" };
		const Site hazards{ mu(0x2E4, 0x2FF, 0x312), 0xE8, "the hazards' update" };
		const Site casters{ mu(0x2F0, 0x30B, 0x31E), 0xE8, "the magic casters' update" };
		const Site imageSpace{ mu(0x31A, 0x325, 0x338), 0xE8, "the ImageSpace block" };
		const Site splatter{ mu(0x3EF, 0x72D, 0x73F), 0xE8, "the screen splatter" };
		const Site interfaceEffects{ mu(0x403, 0x741, 0x753), 0xE8, "the interface effects" };
		const Site grid{ mu(0x47B, 0x825, 0x837), 0xE8, "the grid update" };
		const Site tempEffects{ mu(0x53C, 0x8E6, 0x8F8), 0xE8, "the temp effects" };
		const Site finishProjectiles{ mu(0x548, 0x8F2, 0x904), 0xE8, "the pending projectiles" };
		const Site tempNodes{ mu(0x554, 0x8FE, 0x910), 0xE8, "the temp-node root update" };
		const Site timeManager{ mu(0x5E3, 0xAA8, 0xABA), 0xE8, "UpdateTimeManager" };
		// The process-list group: one call on SE (35569), six on AE.
		const std::array<Site, 6> lists{ {
			{ ae ? mu(0, 0x7B2, 0x7C4) : mu(0x446, 0, 0), 0xE8, "the process-list group" },
			{ ae ? mu(0, 0x7BE, 0x7D0) : 0, 0xE8, "ProcessQueuedLevelChecks" },
			{ ae ? mu(0, 0x7CA, 0x7DC) : 0, 0xE8, "the process lists' move queue" },
			{ ae ? mu(0, 0x7D6, 0x7E8) : 0, 0xE8, "the package locations queue" },
			{ ae ? mu(0, 0x7E2, 0x7F4) : 0, 0xE8, "the anim position queue" },
			{ ae ? mu(0, 0x7EE, 0x800) : 0, 0xE8, "the sync position queue" },
		} };
		// The player's parts in the frame jobs.
		const Site playerAnim{ At(38099, 0x1B, 39055, 0x1B), 0xE9, "the Player animation job's tail call" };
		const Site footIkClear{ At(38099, 0xB, 39055, 0xB), 0xE8, "the Player animation job's foot IK clear" };
		const Site playerMove{ At(40296, 0x185, 41306, 0x189), 0xE8, "the player's movement job queue" };
		const Site player3D{ At(38133, 0x183, 39089, 0x19B), 0xE8, "Non render-safe AI's player 3D update" };
		const Site playerEquips{ At(38133, 0x196, 39089, 0x1AE), 0xE8, "Non render-safe AI's player equips" };
		const Site player3DWait{ At(39446, 0xA1, 40522, 0xA1), 0xE8, "the player 3D update's stage wait" };

		for (const auto& site : { clear, start, player, trees, w1, projectiles, hazards, casters, imageSpace, splatter, interfaceEffects, grid, tempEffects, finishProjectiles,
				 tempNodes, timeManager, playerAnim, footIkClear, playerMove, player3D, playerEquips, player3DWait })
			Opcode(site.at, site.op, site.name);
		for (const auto& site : lists)
			if (site.at)
				Opcode(site.at, site.op, site.name);
		// A plugin that loaded before CS and hooked a site CS skips sits inside the thunk's call, so it is skipped too.
		namespace Check = RenderGraph::Engine::CodeCheck;
		for (const auto& site : { clear, start, trees, w1, projectiles, hazards, casters, imageSpace, splatter, interfaceEffects, grid, tempEffects, finishProjectiles, tempNodes })
			Check::NoteSkippedHook("simulation lane", site.name, site.at, "on main-only passes", "runs at the simulation rate rather than every pass");
		for (const auto& site : lists)
			if (site.at)
				Check::NoteSkippedHook("simulation lane", site.name, site.at, "on main-only passes", "runs at the simulation rate rather than every pass");
		// The main thread runs the player's parts by calling the engine's functions directly.
		for (const auto& site : { playerAnim, playerMove, player3D, playerEquips })
			Check::NoteSkippedHook("simulation lane", site.name, site.at, "in the frame jobs, where the main thread calls the engine's function instead",
				"does not run");

		stl::write_thunk_call<ClearLists>(clear.at);
		stl::write_thunk_call<LaneCall<0>>(start.at);
		stl::write_thunk_call<UpdatePlayer>(player.at);
		stl::write_thunk_call<LaneCall<1>>(trees.at);
		stl::write_thunk_call<LaneCall<2>>(w1.at);
		stl::write_thunk_call<LaneCall<3>>(projectiles.at);
		stl::write_thunk_call<LaneCall<4>>(hazards.at);
		stl::write_thunk_call<LaneCall<5>>(casters.at);
		if (ae)
			stl::write_thunk_call<ImageSpaceGate>(imageSpace.at);
		else
			stl::write_thunk_call<LaneCall<6>>(imageSpace.at);
		stl::write_thunk_call<LaneCall<7>>(splatter.at);
		stl::write_thunk_call<LaneCallDelta<0>>(interfaceEffects.at);
		stl::write_thunk_call<LaneCall<8>>(grid.at);
		stl::write_thunk_call<LaneCallDelta<1>>(tempEffects.at);
		stl::write_thunk_call<LaneCall<9>>(finishProjectiles.at);
		stl::write_thunk_call<LaneCall<10>>(tempNodes.at);
		stl::write_thunk_call<TimeManager>(timeManager.at);
		stl::write_thunk_call<LaneCall<11>>(lists[0].at);
		if (ae) {
			stl::write_thunk_call<LaneCall<12>>(lists[1].at);
			stl::write_thunk_call<LaneCall<13>>(lists[2].at);
			stl::write_thunk_call<LaneCall<14>>(lists[3].at);
			stl::write_thunk_call<LaneCall<15>>(lists[4].at);
			stl::write_thunk_call<LaneCall<16>>(lists[5].at);
		}
		stl::write_thunk_jmp<PlayerInChain<0>>(playerAnim.at);
		stl::write_thunk_call<FootIk::Clear>(footIkClear.at);
		stl::write_thunk_call<PlayerInChain<1>>(playerMove.at);
		stl::write_thunk_call<PlayerInChain<2>>(player3D.at);
		stl::write_thunk_call<PlayerInChain<3>>(playerEquips.at);
		stl::write_thunk_call<Player3DWait>(player3DWait.at);
		// First at the frame-job wait: the deferred time manager must run before the per-iteration sky and grass jobs read the delta.
		if (!RenderGraph::Engine::MainTick::AddFirst("the simulation lane's sync point", AtFrameJobsJoined))
			RenderGraph::Fatal("simulation lane", "the frame-job wait could not be hooked");
		g_installed = true;
		::Testing::RegisterExitReport([] { logger::info("{}", StatsLine()); });
		Tail::g_available = Tail::Install(REL::RelocationID(35565, 36564).address());
		logger::info("[Lane] installed at {} Hz: Main::Update split into the main iteration and the lane step, on a fixed grid", GetRate());
	}

	void OnDataLoaded()
	{
		if (!g_installed)
			return;
		ListWatch::Install();
		g_watch.on = Switches::On("CS_SIM_LANE_WATCH");
		if (g_watch.on)
			::Testing::RegisterExitReport([] { logger::info("{}", DeltaWatchLines()); });
		if (Switches::On("CS_SIM_LANE_PROBE")) {
			if (auto* events = RE::ScriptEventSourceHolder::GetSingleton()) {
				events->AddEventSink<RE::TESHitEvent>(&g_hitProbe);
				g_probing = true;
			}
		}
		auto* slot = reinterpret_cast<ShaderTimerFn*>(REL::RelocationID(527658, 414570).address());
		if (!*slot || *slot == &ShaderTimer) {
			logger::warn("[Lane] the shader timers' callback is not set; its deltas follow the lane step on lane passes");
			return;
		}
		g_shaderTimer = *slot;
		*slot = &ShaderTimer;
	}
}
