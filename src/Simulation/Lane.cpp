// The simulation lane (B5). See Lane.h and docs/development/plans/rw-b5.md.

#include "Simulation/Lane.h"

#include "Features/CameraLatencyFix/UpdateChain.h"
#include "RenderGraph/Engine/MainTick.h"
#include "RenderGraph/Switches.h"
#include "Testing/Testing.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <string>
#include <mutex>
#include <unordered_map>
#include <vector>

#include <TlHelp32.h>

namespace Simulation::Lane
{
	namespace
	{
		std::atomic<std::uint32_t> g_mode{ static_cast<std::uint32_t>(Mode::Decoupled) };
		std::atomic<std::uint32_t> g_rate{ kRateDefault };
		bool g_available = false;

		// The engine's longest frame delta: BSTimer::Update clamps one update to 1/6 s.
		constexpr float kMaxStepSeconds = 1.0f / 6.0f;
		// A lane step at the latest after this long, whatever the rate.
		constexpr float kForceStepSeconds = 0.25f;

		/** @brief The current pass. Main thread, except the two atomics, which the frame jobs read. */
		struct Pass
		{
			bool active = false;     // an unpaused pass (Main::Update's clear call ran)
			bool decoupled = false;  // the pass runs the split
			bool lane = false;       // the pass runs the lane step (always in lockstep)
			float mainGame = 0.0f, mainReal = 0.0f;
			float laneGame = 0.0f, laneReal = 0.0f;
			RE::Main* main = nullptr;
			std::chrono::steady_clock::time_point begin{};
		};
		Pass g_pass;
		// The pass is decoupled: the frame jobs skip the player's parts (they ran on the main thread).
		std::atomic<bool> g_chainDecoupled{ false };
		// The pass runs no lane step: the main thread skips the lane's call sites. Main thread only.
		bool g_mainOnly = false;
		// The last pass's main game seconds, for CS's readers of the frame delta (FrameSeconds).
		std::atomic<float> g_mainSeconds{ 0.0f };
		// The inline player 3D update runs: its wait for stage 7 is skipped.
		thread_local bool t_inline3D = false;

		float g_accGame = 0.0f, g_accReal = 0.0f;
		std::uint64_t g_steps = 0;
		// NpcGeneration: stepped at each sync point, or at each call when nothing is kept. Main thread.
		std::uint64_t g_npcGeneration = 1;

		struct Window
		{
			std::uint64_t passes = 0, lanePasses = 0, mainOnly = 0;
			double laneGame = 0.0, laneReal = 0.0, mainReal = 0.0;
			double lanePassMs = 0.0, mainPassMs = 0.0, longestMs = 0.0;  // the pass's main-thread time from its first unpaused call to the sync point
			std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
		};
		Window g_window;
		std::atomic<std::uint64_t> g_totalPasses{ 0 }, g_totalLane{ 0 }, g_totalMainOnly{ 0 };
		std::atomic<std::uint64_t> g_skips{ 0 }, g_chainSkips{ 0 }, g_messages{ 0 };

		// The engine's timer and time globals.
		float* g_delta = nullptr;          // BSTimer.delta (SE 523660 / AE 410199)
		float* g_realDelta = nullptr;      // BSTimer.realTimeDelta (SE 523661 / AE 410200)
		float* g_frameAnimTime = nullptr;  // Main::QFrameAnimTime (SE 516940 / AE 403447)
		std::uint32_t* g_complex = nullptr;  // gSceneComplexCounter (SE 516932 / AE 403438)

		template <class T>
		T Fn(int a_se, int a_ae)
		{
			return reinterpret_cast<T>(REL::RelocationID(a_se, a_ae).address());
		}

		/** @brief A call or jump site: SE function id and offset, AE function id and offset. */
		std::uintptr_t At(int a_seFn, std::ptrdiff_t a_seOff, int a_aeFn, std::ptrdiff_t a_aeOff)
		{
			return REL::Module::IsAE() ? REL::ID(a_aeFn).address() + a_aeOff : REL::ID(a_seFn).address() + a_seOff;
		}

		bool Opcode(std::uintptr_t a_site, std::uint8_t a_op, const char* a_name)
		{
			if (*reinterpret_cast<const std::uint8_t*>(a_site) == a_op)
				return true;
			logger::error("[Lane] {} at {:#x} is not the engine's code (another plugin patched it); the lane stays in lockstep", a_name, a_site);
			return false;
		}

		void LogWindow()
		{
			const auto now = std::chrono::steady_clock::now();
			const double seconds = std::chrono::duration<double>(now - g_window.start).count();
			if (seconds < 10.0)
				return;
			const auto& w = g_window;
			const double lane = (std::max<double>)(static_cast<double>(w.lanePasses), 1.0);
			logger::info("[Lane] window: {} ({} Hz); {:.1f} passes/s, {:.1f} lane steps/s, {:.1f} main-only/s; lane step {:.2f} ms game, {:.2f} ms real; pass {:.2f} ms; "
						 "lane pass {:.2f} ms, main-only pass {:.2f} ms, longest {:.2f} ms",
				GetMode() == Mode::Decoupled ? "decoupled" : "lockstep", GetRate(), w.passes / seconds, w.lanePasses / seconds, w.mainOnly / seconds,
				1000.0 * w.laneGame / lane, 1000.0 * w.laneReal / lane, 1000.0 * w.mainReal / (std::max<double>)(static_cast<double>(w.passes), 1.0),
				w.lanePassMs / lane, w.mainPassMs / (std::max<double>)(static_cast<double>(w.mainOnly), 1.0), w.longestMs);
			g_window = {};
			g_window.start = now;
		}

		/**
		* @brief CS_SIM_LANE_WATCH=1: which threads read the engine's frame-delta globals while a lane pass waits for its frame jobs
		* (rw-b5b, race 5 of the overlapped lane). Hardware data breakpoints (DR0-DR2, read or write, 4 bytes) on BSTimer.delta,
		* realTimeDelta and QFrameAnimTime are set on every thread but the main one once the game runs; a vectored handler counts each
		* hit by the instruction after the access, and only while the main thread waits at the frame-job wait of a lane pass. Those are
		* the lane's readers that an overlapped lane step would race with the main iteration's own delta. Diagnostic only.
		*/
		struct DeltaWatch
		{
			bool on = false;
			bool armed = false;
			DWORD mainThread = 0;
			std::atomic<bool> window{ false };
			std::mutex mutex;
			std::unordered_map<std::uintptr_t, std::array<std::uint64_t, 3>> hits;  // the instruction after the access, per global
			std::atomic<std::uint64_t> outside{ 0 }, threads{ 0 }, windows{ 0 };
		};
		DeltaWatch g_watch;

		LONG CALLBACK OnDebugTrap(EXCEPTION_POINTERS* a_info)
		{
			if (a_info->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP)
				return EXCEPTION_CONTINUE_SEARCH;
			auto* context = a_info->ContextRecord;
			const auto which = context->Dr6 & 0x7;
			if (!which)
				return EXCEPTION_CONTINUE_SEARCH;
			context->Dr6 = 0;
			if (!g_watch.window.load(std::memory_order_acquire)) {
				g_watch.outside.fetch_add(1, std::memory_order_relaxed);
				return EXCEPTION_CONTINUE_EXECUTION;
			}
			const std::size_t index = (which & 1) ? 0 : (which & 2) ? 1 : 2;
			std::scoped_lock lock(g_watch.mutex);
			++g_watch.hits[static_cast<std::uintptr_t>(context->Rip)][index];
			return EXCEPTION_CONTINUE_EXECUTION;
		}

		/** @brief Sets the data breakpoints on every thread of the process but the main one. Main thread, once. */
		void ArmDeltaWatch()
		{
			g_watch.armed = true;
			g_watch.mainThread = GetCurrentThreadId();
			if (!AddVectoredExceptionHandler(1, &OnDebugTrap)) {
				logger::warn("[Lane] watch: no vectored handler; the delta watch is off");
				return;
			}
			const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
			if (snapshot == INVALID_HANDLE_VALUE)
				return;
			THREADENTRY32 entry{ .dwSize = sizeof(entry) };
			const DWORD process = GetCurrentProcessId();
			for (BOOL ok = Thread32First(snapshot, &entry); ok; ok = Thread32Next(snapshot, &entry)) {
				if (entry.th32OwnerProcessID != process || entry.th32ThreadID == g_watch.mainThread)
					continue;
				const HANDLE thread = OpenThread(THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_SUSPEND_RESUME, FALSE, entry.th32ThreadID);
				if (!thread)
					continue;
				if (SuspendThread(thread) != static_cast<DWORD>(-1)) {
					CONTEXT context{};
					context.ContextFlags = CONTEXT_DEBUG_REGISTERS;
					if (GetThreadContext(thread, &context)) {
						context.Dr0 = reinterpret_cast<DWORD64>(g_delta);
						context.Dr1 = reinterpret_cast<DWORD64>(g_realDelta);
						context.Dr2 = reinterpret_cast<DWORD64>(g_frameAnimTime);
						// L0, L1, L2 on; each read or write (RW 11) of 4 bytes (LEN 11).
						context.Dr7 = (1ull << 0) | (1ull << 2) | (1ull << 4) | (0xFull << 16) | (0xFull << 20) | (0xFull << 24);
						if (SetThreadContext(thread, &context))
							g_watch.threads.fetch_add(1, std::memory_order_relaxed);
					}
					ResumeThread(thread);
				}
				CloseHandle(thread);
			}
			CloseHandle(snapshot);
			logger::info("[Lane] watch: data breakpoints on the frame-delta globals on {} threads", g_watch.threads.load());
		}

		std::string DeltaWatchLines()
		{
			if (!g_watch.on)
				return {};
			std::vector<std::pair<std::uintptr_t, std::array<std::uint64_t, 3>>> sorted;
			{
				std::scoped_lock lock(g_watch.mutex);
				sorted.assign(g_watch.hits.begin(), g_watch.hits.end());
			}
			const auto total = [](const auto& a_item) { return a_item.second[0] + a_item.second[1] + a_item.second[2]; };
			std::ranges::sort(sorted, [&](const auto& a, const auto& b) { return total(a) > total(b); });
			auto out = fmt::format("[Lane] watch: {} windows (lane passes' frame-job waits), {} threads armed, {} hits outside the windows; readers in the windows:",
				g_watch.windows.load(), g_watch.threads.load(), g_watch.outside.load());
			const auto base = REL::Module::get().base();
			for (const auto& [rip, counts] : sorted) {
				HMODULE module = nullptr;
				char name[MAX_PATH] = "?";
				if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCSTR>(rip), &module))
					GetModuleFileNameA(module, name, MAX_PATH);
				const std::string_view file(name);
				const auto slash = file.find_last_of("\\/");
				out += fmt::format("\n  {:#x} ({} +{:#x}; game {:#x}): delta {}, realTimeDelta {}, QFrameAnimTime {}", rip, file.substr(slash == std::string_view::npos ? 0 : slash + 1),
					rip - reinterpret_cast<std::uintptr_t>(module), rip - base + 0x140000000, counts[0], counts[1], counts[2]);
			}
			return out;
		}

		// ---- the player's main iteration ----

		/** @brief The player's movement and animation, as the movement and Player animation jobs run them. Main thread. */
		void PlayerMovementAndAnimation()
		{
			auto* player = RE::PlayerCharacter::GetSingleton();
			auto* lists = RE::ProcessLists::GetSingleton();
			if (!player || !lists)
				return;
			// The movement queue (SE 40296 / AE 41306): the player's entry with delta x the player's time multiplier, when
			// ProcessLists +0x1E5 (run movement) is set; UpdatePlayerMovementJob calls SE 36359 / AE 37350.
			const bool runMovement = *reinterpret_cast<const bool*>(reinterpret_cast<std::uintptr_t>(lists) + 0x1E5);
			if (player->GetActorRuntimeData().currentProcess && runMovement) {
				using Multiplier = float (*)(void*);
				using Move = void (*)(RE::Actor*, float);
				static const auto multiplier = Fn<Multiplier>(43104, 44301);
				static const auto move = Fn<Move>(36359, 37350);
				void* vats = RE::VATS::GetSingleton();
				move(player, *g_delta * (vats ? multiplier(vats) : 1.0f));
			}
			// The Player animation job's tail call (SE 40358 / AE 41371): the graph update and the pose, with its own gate.
			using Animate = void (*)(RE::ProcessLists*);
			static const auto animate = Fn<Animate>(40358, 41371);
			animate(lists);
		}

		/** @brief The player's part of Non render-safe AI (SE 39446 / AE 40522, then the equip queue, SE 38789 / AE 39814). Main thread. */
		void Player3D()
		{
			auto* player = RE::PlayerCharacter::GetSingleton();
			auto* lists = RE::ProcessLists::GetSingleton();
			if (!player || !lists || !player->Get3D())
				return;
			using Counter = void (*)(RE::ProcessLists*, bool);
			using Update3D = void (*)(RE::PlayerCharacter*);
			using Equips = void (*)(RE::AIProcess*, RE::Actor*);
			static const auto counter = Fn<Counter>(40365, 41379);
			static const auto update3D = Fn<Update3D>(39446, 40522);
			static const auto equips = Fn<Equips>(38789, 39814);
			// The job raises the world-pass counter around its actors and the player (the mount's pass needs it).
			counter(lists, true);
			t_inline3D = true;
			update3D(player);
			if (auto* process = player->GetActorRuntimeData().currentProcess)
				equips(process, player);
			t_inline3D = false;
			counter(lists, false);
		}

		/** @brief The lane step's time in the engine's globals, for the lane's span of the pass. Main thread, before the frame jobs start. */
		void EnterLaneTime()
		{
			float game = g_accGame, real = g_accReal;
			if (real > kMaxStepSeconds) {
				game *= kMaxStepSeconds / real;
				real = kMaxStepSeconds;
			}
			g_accGame = g_accReal = 0.0f;
			g_pass.laneGame = game;
			g_pass.laneReal = real;
			*g_delta = game;
			*g_realDelta = real;
			*g_frameAnimTime = game;
			// What UpdateTimeManager tells the Havok world (SE 76017 / AE 77850).
			using SetFrameDelta = void (*)(float, bool, bool);
			static const auto setFrameDelta = Fn<SetFrameDelta>(76017, 77850);
			const auto* vats = RE::VATS::GetSingleton();
			const bool vatsMode = vats && *reinterpret_cast<const std::int32_t*>(reinterpret_cast<std::uintptr_t>(vats) + 0x20) == 4;
			setFrameDelta(game, *g_complex != 0, vatsMode);
		}

		/** @brief Back to the main iteration's time. Main thread, after the frame-job wait (nothing else runs). */
		void LeaveLaneTime()
		{
			*g_delta = g_pass.mainGame;
			*g_realDelta = g_pass.mainReal;
			*g_frameAnimTime = g_pass.mainGame;
		}

		/** @brief Main::Update's first unpaused call: the pass's mode and whether it steps the lane. */
		void BeginPass()
		{
			g_pass = {};
			g_pass.active = true;
			if (g_window.passes == 0 && g_window.mainOnly == 0)
				g_window.start = std::chrono::steady_clock::now();
			g_pass.main = RE::Main::GetSingleton();
			g_pass.begin = std::chrono::steady_clock::now();
			g_pass.mainGame = *g_delta;
			g_pass.mainReal = *g_realDelta;
			g_mainSeconds.store(g_pass.mainGame, std::memory_order_relaxed);
			g_pass.decoupled = g_available && GetMode() == Mode::Decoupled;
			if (!g_pass.decoupled) {
				g_accGame = g_accReal = 0.0f;
				g_pass.lane = true;
				g_pass.laneGame = g_pass.mainGame;
				g_pass.laneReal = g_pass.mainReal;
				return;
			}
			g_accGame += g_pass.mainGame;
			g_accReal += g_pass.mainReal;
			const float period = 1.0f / static_cast<float>(GetRate());
			g_pass.lane = g_accReal + 0.5f * g_pass.mainReal >= period || g_accReal >= kForceStepSeconds;
			g_mainOnly = !g_pass.lane;
			g_chainDecoupled.store(true, std::memory_order_release);
		}

		// ---- Main::Update's call sites ----

		/** @brief SE 35565 +0x281 / AE 36564 +0x29A: the dynamic lists' clear, the first call of an unpaused pass. */
		struct ClearLists
		{
			static void thunk()
			{
				BeginPass();
				if (!g_pass.decoupled) {
					func();
					return;
				}
				if (g_mainOnly)
					return;
				// A lane pass: the player's main iteration first, with the main iteration's delta, before any frame job reads it.
				UpdatePlayerOriginal(g_pass.main);
				PlayerMovementAndAnimation();
				EnterLaneTime();
				func();
			}
			static void UpdatePlayerOriginal(RE::Main* a_main);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief SE 35565 +0x28E / AE 36564 +0x2A7: Main::UpdatePlayer (SE 35578 / AE 36581). */
		struct UpdatePlayer
		{
			static void thunk(RE::Main* a_main)
			{
				if (!g_pass.active || !g_pass.decoupled) {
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
				func(a_main);
				PlayerMovementAndAnimation();
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		void ClearLists::UpdatePlayerOriginal(RE::Main* a_main)
		{
			UpdatePlayer::func(a_main);
		}

		/** @brief SE 35565 +0x5E3 / AE 36564 +0xAA8: UpdateTimeManager. Decoupled, it runs after the frame-job wait (the lane's jobs read the delta). */
		struct TimeManager
		{
			static void thunk(RE::Main* a_main)
			{
				// The watch: the frame-job wait follows at once. Only a lane pass's wait has the lane's jobs beside it.
				if (g_watch.armed && g_pass.active && g_pass.lane) {
					g_watch.windows.fetch_add(1, std::memory_order_relaxed);
					g_watch.window.store(true, std::memory_order_release);
				}
				if (g_pass.active && g_pass.decoupled)
					return;
				func(a_main);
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
				if (g_mainOnly) {
					g_skips.fetch_add(1, std::memory_order_relaxed);
					return;
				}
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

		/** @brief A player part inside the frame jobs: skipped when the pass is decoupled (it runs on the main thread). Job threads. */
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
			if ((a_index == 1 || a_index == 3) && g_pass.active && g_pass.decoupled && g_pass.lane) {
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
			g_watch.window.store(false, std::memory_order_release);
			if (!g_pass.active)
				return;
			// The watch arms once the game has run a while: every engine and host thread exists by then.
			if (g_watch.on && !g_watch.armed && g_totalPasses.load(std::memory_order_relaxed) >= 2000)
				ArmDeltaWatch();
			if (g_pass.decoupled) {
				if (g_pass.lane)
					LeaveLaneTime();
				Player3D();
				// Without the engine's frame-time smoothing: it drops the longest of the last samples, and decoupled passes alternate
				// short main-only passes with longer lane passes, so the smoothed deltas would sum to less than the wall clock.
				auto* smoothing = reinterpret_cast<std::uint8_t*>(REL::RelocationID(508788, 380751).address());
				const auto userSmoothing = *smoothing;
				*smoothing = 0;
				TimeManager::func(g_pass.main);
				*smoothing = userSmoothing;
			}
			auto& w = g_window;
			const double passMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - g_pass.begin).count();
			(g_pass.lane ? w.lanePassMs : w.mainPassMs) += passMs;
			w.longestMs = (std::max)(w.longestMs, passMs);
			++w.passes;
			w.mainReal += g_pass.mainReal;
			g_totalPasses.fetch_add(1, std::memory_order_relaxed);
			if (g_pass.lane) {
				++g_steps;
				++g_npcGeneration;
				++w.lanePasses;
				w.laneGame += g_pass.laneGame;
				w.laneReal += g_pass.laneReal;
				g_totalLane.fetch_add(1, std::memory_order_relaxed);
				// The sync point: the lane step's jobs, task pool and SKSE tasks ran. Plugins do their NPC work here.
				if (auto* messaging = SKSE::GetMessagingInterface()) {
					SimulationStepPublished message;
					message.decoupled = g_pass.decoupled ? 1 : 0;
					message.step = g_steps;
					message.seconds = g_pass.laneGame;
					message.realSeconds = g_pass.laneReal;
					messaging->Dispatch(kSimulationStepPublished, &message, sizeof(message), nullptr);
					g_messages.fetch_add(1, std::memory_order_relaxed);
				}
			} else {
				++w.mainOnly;
				g_totalMainOnly.fetch_add(1, std::memory_order_relaxed);
			}
			g_pass.active = false;
			g_mainOnly = false;
			g_chainDecoupled.store(false, std::memory_order_release);
			LogWindow();
		}

		/** @brief CS_SIM_LANE_PROBE=1: hit events counted for the correctness tour (hits on the player, by projectiles, on NPCs). */
		struct HitProbe : RE::BSTEventSink<RE::TESHitEvent>
		{
			std::atomic<std::uint64_t> onPlayer{ 0 }, byProjectile{ 0 }, onNpcs{ 0 }, byPlayer{ 0 };
			RE::BSEventNotifyControl ProcessEvent(const RE::TESHitEvent* a_event, RE::BSTEventSource<RE::TESHitEvent>*) override
			{
				if (!a_event)
					return RE::BSEventNotifyControl::kContinue;
				auto* player = RE::PlayerCharacter::GetSingleton();
				const auto* target = a_event->target.get();
				const auto* cause = a_event->cause.get();
				(target && target == player ? onPlayer : onNpcs).fetch_add(1, std::memory_order_relaxed);
				if (cause && cause == player)
					byPlayer.fetch_add(1, std::memory_order_relaxed);
				if (a_event->projectile)
					byProjectile.fetch_add(1, std::memory_order_relaxed);
				return RE::BSEventNotifyControl::kContinue;
			}
		};
		HitProbe g_hitProbe;
		bool g_probing = false;

		Mode ModeFromEnvironment(Mode a_fallback)
		{
			const auto value = Switches::Value("CS_SIM_LANE");
			if (value == "lockstep")
				return Mode::Lockstep;
			if (value == "decoupled")
				return Mode::Decoupled;
			if (!value.empty())
				logger::warn("[Lane] CS_SIM_LANE={} is not lockstep or decoupled; ignored", value);
			return a_fallback;
		}
	}

	Mode GetMode() noexcept
	{
		return static_cast<Mode>(g_mode.load(std::memory_order_relaxed));
	}

	void SetMode(Mode a_mode) noexcept
	{
		g_mode.store(static_cast<std::uint32_t>(ModeFromEnvironment(a_mode)), std::memory_order_relaxed);
	}

	std::uint32_t GetRate() noexcept
	{
		return g_rate.load(std::memory_order_relaxed);
	}

	void SetRate(std::uint32_t a_rate) noexcept
	{
		if (const auto value = Switches::Value("CS_SIM_LANE_RATE"); !value.empty())
			a_rate = static_cast<std::uint32_t>(std::strtoul(std::string(value).c_str(), nullptr, 10));
		g_rate.store(std::clamp(a_rate, kRateMin, kRateMax), std::memory_order_relaxed);
	}

	bool Available() noexcept
	{
		return g_available;
	}

	float FrameSeconds() noexcept
	{
		if (g_available && GetMode() == Mode::Decoupled)
			return g_mainSeconds.load(std::memory_order_relaxed);
		return g_delta ? *g_delta : 0.0f;
	}

	bool MainOnlyPass() noexcept
	{
		return g_mainOnly;
	}

	std::uint64_t NpcGeneration() noexcept
	{
		if (!g_available || GetMode() != Mode::Decoupled)
			return ++g_npcGeneration;
		return g_npcGeneration;
	}

	void Install()
	{
		g_delta = reinterpret_cast<float*>(REL::RelocationID(523660, 410199).address());
		g_realDelta = reinterpret_cast<float*>(REL::RelocationID(523661, 410200).address());
		g_frameAnimTime = reinterpret_cast<float*>(REL::RelocationID(516940, 403447).address());
		g_complex = reinterpret_cast<std::uint32_t*>(REL::RelocationID(516932, 403438).address());
		SetMode(GetMode());
		SetRate(GetRate());
		if (REL::Module::IsVR())
			return;
		const auto version = REL::Module::get().version();
		if (version != REL::Version(1, 6, 1170, 0) && version != REL::Version(1, 5, 97, 0)) {
			logger::info("[Lane] runtime {} is not AE 1.6.1170 or SE 1.5.97: the lane stays in lockstep", version.string());
			return;
		}

		struct Site
		{
			std::uintptr_t at;
			std::uint8_t op;
			const char* name;
		};
		const bool ae = REL::Module::IsAE();
		// Main::Update: SE 35565, AE 36564 (rw-b5.md, section 2, the call-site table).
		const auto mu = [](std::ptrdiff_t a_se, std::ptrdiff_t a_ae) { return At(35565, a_se, 36564, a_ae); };
		const Site clear{ mu(0x281, 0x29A), 0xE8, "the dynamic lists' clear" };
		const Site start{ mu(0x286, 0x29F), 0xE8, "StartFrameJobs" };
		const Site player{ mu(0x28E, 0x2A7), 0xE8, "Main::UpdatePlayer" };
		const Site trees{ mu(0x2BB, 0x2D6), 0xE8, "BSTreeManager" };
		const Site w1{ mu(0x2CC, 0x2E7), 0xE8, "WaitForJobTask(0, 0x18)" };
		const Site projectiles{ mu(0x2D8, 0x2F3), 0xE8, "the projectile update" };
		const Site hazards{ mu(0x2E4, 0x2FF), 0xE8, "the hazards' update" };
		const Site casters{ mu(0x2F0, 0x30B), 0xE8, "the magic casters' update" };
		const Site imageSpace{ mu(0x31A, 0x325), 0xE8, "the ImageSpace block" };
		const Site splatter{ mu(0x3EF, 0x72D), 0xE8, "the screen splatter" };
		const Site interfaceEffects{ mu(0x403, 0x741), 0xE8, "the interface effects" };
		const Site grid{ mu(0x47B, 0x825), 0xE8, "the grid update" };
		const Site tempEffects{ mu(0x53C, 0x8E6), 0xE8, "the temp effects" };
		const Site finishProjectiles{ mu(0x548, 0x8F2), 0xE8, "the pending projectiles" };
		const Site tempNodes{ mu(0x554, 0x8FE), 0xE8, "the temp-node root update" };
		const Site timeManager{ mu(0x5E3, 0xAA8), 0xE8, "UpdateTimeManager" };
		// The process-list group: one call on SE (35569), six on AE.
		const std::array<Site, 6> lists{ {
			{ ae ? mu(0, 0x7B2) : mu(0x446, 0), 0xE8, "the process-list group" },
			{ ae ? mu(0, 0x7BE) : 0, 0xE8, "ProcessQueuedLevelChecks" },
			{ ae ? mu(0, 0x7CA) : 0, 0xE8, "the process lists' move queue" },
			{ ae ? mu(0, 0x7D6) : 0, 0xE8, "the package locations queue" },
			{ ae ? mu(0, 0x7E2) : 0, 0xE8, "the anim position queue" },
			{ ae ? mu(0, 0x7EE) : 0, 0xE8, "the sync position queue" },
		} };
		// The player's parts in the frame jobs.
		const Site playerAnim{ At(38099, 0x1B, 39055, 0x1B), 0xE9, "the Player animation job's tail call" };
		const Site playerMove{ At(40296, 0x185, 41306, 0x189), 0xE8, "the player's movement job queue" };
		const Site player3D{ At(38133, 0x183, 39089, 0x19B), 0xE8, "Non render-safe AI's player 3D update" };
		const Site playerEquips{ At(38133, 0x196, 39089, 0x1AE), 0xE8, "Non render-safe AI's player equips" };
		const Site player3DWait{ At(39446, 0xA1, 40522, 0xA1), 0xE8, "the player 3D update's stage wait" };

		bool ok = true;
		for (const auto& site : { clear, start, player, trees, w1, projectiles, hazards, casters, imageSpace, splatter, interfaceEffects, grid, tempEffects, finishProjectiles,
				 tempNodes, timeManager, playerAnim, playerMove, player3D, playerEquips, player3DWait })
			ok = Opcode(site.at, site.op, site.name) && ok;
		for (const auto& site : lists)
			if (site.at)
				ok = Opcode(site.at, site.op, site.name) && ok;
		if (!ok)
			return;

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
		stl::write_thunk_call<PlayerInChain<1>>(playerMove.at);
		stl::write_thunk_call<PlayerInChain<2>>(player3D.at);
		stl::write_thunk_call<PlayerInChain<3>>(playerEquips.at);
		stl::write_thunk_call<Player3DWait>(player3DWait.at);
		// First at the frame-job wait: the deferred time manager must run before the per-iteration sky and grass jobs read the delta.
		if (!RenderGraph::Engine::MainTick::AddFirst("the simulation lane's sync point", AtFrameJobsJoined)) {
			logger::error("[Lane] the frame-job wait is not hooked; the lane stays in lockstep");
			return;
		}
		g_available = true;
		::Testing::RegisterExitReport([] { logger::info("{}", StatsLine()); });
		logger::info("[Lane] installed: {} at {} Hz; Main::Update split into the main iteration and the lane step (hooks pass through in lockstep)",
			GetMode() == Mode::Decoupled ? "decoupled" : "lockstep", GetRate());
	}

	void OnDataLoaded()
	{
		if (!g_available)
			return;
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

	std::string StatsLine()
	{
		return fmt::format("[Lane] totals: {} passes, {} lane steps, {} main-only; {} lane call sites skipped, {} player parts skipped in the frame jobs, {} step messages sent",
			g_totalPasses.load(), g_totalLane.load(), g_totalMainOnly.load(), g_skips.load(), g_chainSkips.load(), g_messages.load()) +
		       (g_probing ? fmt::format("; hits: {} on the player, {} on others, {} by the player, {} by projectiles", g_hitProbe.onPlayer.load(), g_hitProbe.onNpcs.load(),
										g_hitProbe.byPlayer.load(), g_hitProbe.byProjectile.load()) :
							"");
	}
}
