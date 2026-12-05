// The simulation lane. See Lane.h and docs/development/plans/rw-b5.md.

#include "Simulation/Lane.h"
#include "Compat/Compat.h"
#include "Simulation/Physics.h"
#include "Simulation/Publication.h"

#include "Features/CameraLatencyFix/UpdateChain.h"
#include "RenderGraph/Engine/MainTick.h"
#include "RenderGraph/Engine/CodeCheck.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/Engine/Native/Native.h"
#include "Utils/Switches.h"
#include "Snapshot/CopyGroup.h"
#include "Snapshot/SideEffects.h"
#include "Testing/Testing.h"
#include "Utils/FrameTiming.h"
#include "Utils/AtomicStats.h"
#include "Utils/Runtime.h"
#include "Utils/VersionedRelocation.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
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
			// The window's split of the pass: main-thread CPU and the present's wait at its start, the player's part before the frame
			// jobs, and the frame-job wait's start.
			double cpuAtBegin = 0.0, waitAtBegin = 0.0, playerMs = 0.0, moveAnimMs = 0.0;
			std::chrono::steady_clock::time_point jobWaitBegin{};
		};
		Pass g_pass;
		// The pass is decoupled: the frame jobs skip the player's parts (they ran on the main thread).
		std::atomic<bool> g_chainDecoupled{ false };
		// The pass runs no lane step: the main thread skips the lane's call sites. Main thread only.
		bool g_mainOnly = false;
		// The pass is a lane pass whose lists 5-7 run beside the main passes that follow. Main thread only.
		bool g_overlapPass = false;
		// The last pass's main game seconds, for CS's readers of the frame delta (FrameSeconds).
		std::atomic<float> g_mainSeconds{ 0.0f };
		// The inline player 3D update runs: its wait for stage 7 is skipped.
		thread_local bool t_inline3D = false;

		float g_accGame = 0.0f, g_accReal = 0.0f;
		// The step rule's phase: real time against a fixed grid of lane periods. A pass steps the lane when its end is the nearest to the
		// next grid point, and the grid moves on by one period, so the steps keep the configured rate however the passes fall.
		float g_phase = 0.0f;
		std::uint64_t g_steps = 0;
		// NpcGeneration: stepped at each sync point, or at each call when nothing is kept. Main thread.
		std::uint64_t g_npcGeneration = 1;
		// The texture transforms' buffer (BSShaderManager::State +0x120) flips once a lane step: at the first pass after a step's
		// list 4, where the step's controllers wrote the other buffer. Main::Update flips it every unpaused pass; a main-only pass that
		// follows no step flips it back, so the passes between two steps read the newest step's values, not two steps in turn. Main thread.
		bool g_flipOwed = true;
		std::uint64_t g_textureStep = 1;
		// Every flip of that buffer, in every mode: the controllers stamp their texcoord records with it (TextureFlips).
		std::atomic<std::uint64_t> g_textureFlips{ 1 };
		std::atomic<std::uint64_t> g_flipsUndone{ 0 };

		struct Window
		{
			std::uint64_t passes = 0, lanePasses = 0, mainOnly = 0;
			double laneGame = 0.0, laneReal = 0.0, mainReal = 0.0;
			double lanePassMs = 0.0, mainPassMs = 0.0, longestMs = 0.0;  // the pass's main-thread time from its first unpaused call to the sync point
			// Per lane / main-only pass: main-thread CPU, the present's wait (when the main thread presents), the frame-job wait.
			double laneCpuMs = 0.0, mainCpuMs = 0.0, lanePresentMs = 0.0, mainPresentMs = 0.0, laneJobWaitMs = 0.0, mainJobWaitMs = 0.0;
			double lanePlayerMs = 0.0, laneMoveAnimMs = 0.0;  // the player's update, and its movement and animation, before a lane pass's frame jobs
			std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
		};
		Window g_window;
		std::atomic<std::uint64_t> g_totalPasses{ 0 }, g_totalLane{ 0 }, g_totalMainOnly{ 0 };
		std::atomic<std::uint64_t> g_skips{ 0 }, g_chainSkips{ 0 }, g_messages{ 0 }, g_earlyStage9{ 0 };

		// The engine's timer and time globals.
		float* g_delta = nullptr;          // BSTimer.delta (SE 523660 / AE 410199)
		float* g_realDelta = nullptr;      // BSTimer.realTimeDelta (SE 523661 / AE 410200)
		float* g_frameAnimTime = nullptr;  // Main::QFrameAnimTime (SE 516940 / AE 403447)
		std::uint32_t* g_complex = nullptr;  // gSceneComplexCounter (SE 516932 / AE 403438)
		float* g_havokFrameDelta = nullptr;  // the Havok world's frame delta: bhkWorld::SetFrameDelta's first store

		template <class T>
		T Fn(int a_se, int a_ae)
		{
			return reinterpret_cast<T>(REL::RelocationID(a_se, a_ae).address());
		}

		/** @brief A call or jump site: SE function id and offset, AE function id and offset (the same on AE 1.6.1170 and 1.7.104). */
		std::uintptr_t At(int a_seFn, std::ptrdiff_t a_seOff, int a_aeFn, std::ptrdiff_t a_aeOff)
		{
			return REL::Module::IsAE() ? REL::ID(a_aeFn).address() + a_aeOff : REL::ID(a_seFn).address() + a_seOff;
		}

		/** @brief A site in Main::Update (SE 35565, AE 36564) by its SE, AE 1.6.1170 and AE 1.7.104 offsets (lane17104.md). */
		std::uintptr_t InMainUpdate(std::ptrdiff_t a_se, std::ptrdiff_t a_ae, std::ptrdiff_t a_ae17)
		{
			return REL::RelocationID(35565, 36564).address() + Util::VersionedRelocation::Select(a_se, a_ae, a_ae17);
		}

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

		void LogWindow()
		{
			const auto now = std::chrono::steady_clock::now();
			const double seconds = std::chrono::duration<double>(now - g_window.start).count();
			if (seconds < 10.0)
				return;
			const auto& w = g_window;
			const double lane = (std::max<double>)(static_cast<double>(w.lanePasses), 1.0);
			const double mainOnly = (std::max<double>)(static_cast<double>(w.mainOnly), 1.0);
			logger::info("[Lane] window: {} ({} Hz); {:.1f} passes/s, {:.1f} lane steps/s, {:.1f} main-only/s; lane step {:.2f} ms game, {:.2f} ms real; pass {:.2f} ms; "
						 "lane pass {:.2f} ms, main-only pass {:.2f} ms, longest {:.2f} ms; lane pass CPU {:.2f}, present wait {:.2f}, frame-job wait {:.2f}, player first {:.2f} + {:.2f} ms; "
						 "main-only pass CPU {:.2f}, present wait {:.2f}, frame-job wait {:.2f} ms",
				GetMode() == Mode::Decoupled ? "decoupled" : "lockstep", GetRate(), w.passes / seconds, w.lanePasses / seconds, w.mainOnly / seconds,
				1000.0 * w.laneGame / lane, 1000.0 * w.laneReal / lane, 1000.0 * w.mainReal / (std::max<double>)(static_cast<double>(w.passes), 1.0),
				w.lanePassMs / lane, w.mainPassMs / mainOnly, w.longestMs, w.laneCpuMs / lane, w.lanePresentMs / lane, w.laneJobWaitMs / lane, w.lanePlayerMs / lane, w.laneMoveAnimMs / lane,
				w.mainCpuMs / mainOnly, w.mainPresentMs / mainOnly, w.mainJobWaitMs / mainOnly);
			g_window = {};
			g_window.start = now;
		}

		/**
		* @brief CS_SIM_LANE_WATCH=1: which threads read the engine's frame-delta globals while a lane pass waits for its frame jobs
		* (race 5 of the overlapped lane). Hardware data breakpoints (DR0-DR2, read or write, 4 bytes) on BSTimer.delta,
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
			std::unordered_map<std::uintptr_t, std::array<std::uint64_t, 4>> hits;  // the instruction after the access, per global
			std::atomic<std::uint64_t> outside{ 0 }, threads{ 0 }, windows{ 0 };
		};
		DeltaWatch g_watch;

		LONG CALLBACK OnDebugTrap(EXCEPTION_POINTERS* a_info)
		{
			if (a_info->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP)
				return EXCEPTION_CONTINUE_SEARCH;
			auto* context = a_info->ContextRecord;
			const auto which = context->Dr6 & 0xF;
			if (!which)
				return EXCEPTION_CONTINUE_SEARCH;
			context->Dr6 = 0;
			if (!g_watch.window.load(std::memory_order_acquire)) {
				g_watch.outside.fetch_add(1, std::memory_order_relaxed);
				return EXCEPTION_CONTINUE_EXECUTION;
			}
			const std::size_t index = (which & 1) ? 0 : (which & 2) ? 1 : (which & 4) ? 2 : 3;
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
						// realTimeDelta has no reader in the tail; the Havok world's step time (just below its frame delta) is watched instead.
						context.Dr1 = reinterpret_cast<DWORD64>(g_havokFrameDelta ? g_havokFrameDelta - 1 : g_realDelta);
						context.Dr2 = reinterpret_cast<DWORD64>(g_frameAnimTime);
						context.Dr3 = reinterpret_cast<DWORD64>(g_havokFrameDelta);
						// L0-L3 on; each read or write (RW 11) of 4 bytes (LEN 11).
						context.Dr7 = (1ull << 0) | (1ull << 2) | (1ull << 4) | (0xFull << 16) | (0xFull << 20) | (0xFull << 24) | (g_havokFrameDelta ? (1ull << 6) | (0xFull << 28) : 0ull);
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
			std::vector<std::pair<std::uintptr_t, std::array<std::uint64_t, 4>>> sorted;
			{
				std::scoped_lock lock(g_watch.mutex);
				sorted.assign(g_watch.hits.begin(), g_watch.hits.end());
			}
			const auto total = [](const auto& a_item) { return a_item.second[0] + a_item.second[1] + a_item.second[2] + a_item.second[3]; };
			std::ranges::sort(sorted, [&](const auto& a, const auto& b) { return total(a) > total(b); });
			auto out = fmt::format("[Lane] watch: {} windows (lane passes' frame-job waits, or overlapped tails from list 4's end to the join), {} threads armed, {} hits outside the windows; readers in the windows:",
				g_watch.windows.load(), g_watch.threads.load(), g_watch.outside.load());
			const auto base = REL::Module::get().base();
			for (const auto& [rip, counts] : sorted) {
				HMODULE module = nullptr;
				char name[MAX_PATH] = "?";
				if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCSTR>(rip), &module))
					GetModuleFileNameA(module, name, MAX_PATH);
				const std::string_view file(name);
				const auto slash = file.find_last_of("\\/");
				out += fmt::format("\n  {:#x} ({} +{:#x}; game {:#x}): delta {}, Havok step time {}, QFrameAnimTime {}, Havok frame delta {}", rip, file.substr(slash == std::string_view::npos ? 0 : slash + 1),
					rip - reinterpret_cast<std::uintptr_t>(module), rip - base + 0x140000000, counts[0], counts[1], counts[2], counts[3]);
			}
			return out;
		}

		// ---- the overlapped tail ----
		//
		// A decoupled lane pass returns from its frame-job wait once list 4 (the Havok step, ragdolls, Papyrus' render-safe pump, IO) is
		// done. Lists 5-7 then run on the host threads beside the main passes that follow, and the next lane pass joins them (the join
		// is the sync point). What runs beside the main thread is cut down to NPC work: the jobs with engine-wide effects run on the main
		// thread instead, at list 4's end (Garbage, Ref movement, Havok reset: their place in the lists) or at the join (Non render-safe
		// AI's ProcessLists and PostAIJobUpdate calls, Post process, Face morphing, Sky, Shared particles, Update grass, Post reset). The
		// input is polled on the main thread every pass. CS reads the simulation publication, not the tail's writes. The tail's
		// writers (the NPC world pass, particles, animated objects) wait only while a plugin's read window is open (CBPC and HDT-SMP
		// write the bones the world pass reads and writes, U1; IED and SDS write actor nodes at Main::Update's epilogue), and the window
		// waits for the writers in flight. The tail's reads of the frame-delta globals go to the lane step's copies.
		namespace Tail
		{
			bool g_available = false;                  // the hooks are in (native)
			std::atomic<bool> g_step{ false };         // the running lane step is overlapped: the job stubs defer, list 4's end waits
			std::atomic<bool> g_outstanding{ false };  // lists 5-7 run beside the main thread
			std::atomic<std::uint32_t> g_list4Done{ 0 }, g_headDone{ 0 };
			void* g_stages = nullptr;                    // BSThreadStagesManager, from the reset call
			bool g_resetSkipped = false;                 // main thread: this pass did not reset the stage events
			float g_laneGame = 0.0f, g_laneReal = 0.0f;  // the overlapped step's time, for the join's work and its message
			std::uint32_t g_entryWindow = 0;             // main thread: the window open after Main::Update's entry (its id), closed at the stage reset
			std::uint32_t g_epilogueWindow = 0;          // main thread: the window open before Main::Update's epilogue (its id), closed at its return
			std::atomic<bool> g_reading{ false };        // the window is open and its writers in flight have ended: nothing may write
			// The watch on scene writes (with the writer publish observe mode's node pass hooks): node passes on other threads while reading.
			std::atomic<std::uint64_t> g_npcRootWrites{ 0 }, g_nodeWrites{ 0 }, g_npcRootWritesBeside{ 0 };
			// Their callers (the game's address of the call), for the exit report.
			std::mutex g_writeCallersLock;
			std::unordered_map<std::uintptr_t, std::uint64_t> g_writeCallers;

			enum Job : std::uint32_t
			{
				kGarbage,
				kRefMovement,
				kHavokReset,
				kPollControls,
				kPostProcess,
				kFaceMorphing,
				kPostReset,
				kVmRenderSafe,  // async only
				kIo,            // async only
				kJobs
			};
			constexpr const char* kJobNames[kJobs] = { "Garbage", "Ref movement", "Havok reset", "Poll controls", "Post process", "Face morphing", "Post reset", "VM render-safe", "IO" };
			std::array<std::atomic<std::uint32_t>, kJobs> g_deferred{};
			std::array<std::atomic<std::uint64_t>, kJobs> g_skipped{};
			// Non render-safe AI's two calls after its actor list.
			std::atomic<bool> g_aiPending{ false }, g_postAiPending{ false };
			float g_aiDelta = 0.0f;

			// The read window and the writers in one word: bit 31 is the open window, bits 16-30 the open window's number, bits 0-15 the
			// writers in flight. A window's id is its open bit and number. A close names the window it ends, so a copy group that ends on a
			// worker after the main thread opened the next window does not close that one.
			constexpr std::uint32_t kOpen = 0x80000000u;
			constexpr std::uint32_t kNumberMask = 0x7FFF0000u, kNumberOne = 0x00010000u, kCountMask = 0x0000FFFFu;
			constexpr std::uint32_t kIdMask = kOpen | kNumberMask;
			std::atomic<std::uint32_t> g_gate{ 0 };
			std::uint32_t g_nextNumber = 0;                   // main thread: the last window's number
			std::atomic<std::uint32_t> g_openSite{ 0 };       // the open window's site (WindowSite), stored before it opens
			thread_local std::uint32_t t_writerDepth = 0;
			thread_local bool t_counted = false;
			// Runs on the writer's thread once its outermost writer span ends, after the read window may open (AfterWriter).
			void (*g_afterWriter)() = nullptr;

			// Async (havokasync.md): the Havok step and the rest of list 4 from Cell animations on run in the tail too. The
			// lane pass waits only for list 4's rows before Cell animations; list 4's end then comes beside a main pass, and the main
			// thread runs the head jobs at its next tick or join. VM render-safe and IO wait for the join. Cell animations and each
			// actor's Ragdoll post physics are gated writers (the physics plugins' read windows), except the
			// step proper, which writes only Havok state.
			bool g_async = false;                       // the async hooks are in
			std::atomic<bool> g_stepAsync{ false };     // this overlapped step runs its Havok step in the tail
			std::atomic<std::uint32_t> g_preStep{ 0 };  // Cell animations was reached: list 4's rows before it are done
			bool g_headRun = false;                     // main thread: this step's head jobs ran
			std::atomic<std::uint64_t> g_list4DoneNs{ 0 };
			// Cell animations' writer span: 1 holds a count, 2 let it go for the step proper.
			std::atomic<int> g_cellScope{ 0 };
			std::uint32_t g_playerHandle = 0;                   // the player's handle, for its Ragdoll post physics
			std::atomic<bool> g_playerRagdollPending{ false };  // the player's Ragdoll post physics waits for the join
			// Work a plugin moved from the tail's Ragdoll post physics to the join, after the player's (DeferAfterRagdolls).
			std::atomic<void (*)(void*)> g_afterRagdolls{ nullptr };
			std::atomic<void*> g_afterRagdollsArg{ nullptr };
			bool g_flipPatched = false;                         // Main::Update's TexcoordOffset flip is CS's (BeginPass, the join)

			struct Stats
			{
				std::atomic<std::uint64_t> steps{ 0 }, joins{ 0 }, joinsAtLane{ 0 }, joinsDone{ 0 }, joinsSpecial{ 0 }, joinsIdle{ 0 }, joinsOther{ 0 }, joinsWaited{ 0 };
				std::atomic<std::uint64_t> joinWaitNs{ 0 }, joinWorkNs{ 0 }, list4WaitNs{ 0 }, headNs{ 0 };
				std::atomic<std::uint64_t> resetsSkipped{ 0 }, passesBeside{ 0 }, windows{ 0 }, windowWaits{ 0 }, windowWaitNs{ 0 }, windowWaitMaxNs{ 0 };
				std::atomic<std::uint64_t> writers{ 0 }, writerWaits{ 0 }, writerWaitNs{ 0 }, uiPumps{ 0 }, mountedJoins{ 0 };
				// Writers that entered while a window was open: must stay 0.
				std::atomic<std::uint64_t> windowBreaches{ 0 };
				// By window site (WindowSite): windows opened, the main thread's waits for the writers in flight, writers that waited for a window.
				std::array<std::atomic<std::uint64_t>, 3> siteWindows{}, siteWaits{}, siteWaitNs{}, siteWriterWaits{}, siteWriterWaitNs{};
				// The tail's last writer's end, after the lane pass released it, summed over steps (how long the tail ran beside main passes).
				std::atomic<std::uint64_t> tailNs{ 0 }, tailMaxNs{ 0 };
				// Async: steps, head jobs at a tick or a join and their delay after list 4's end, the step proper's writer span taken back.
				std::atomic<std::uint64_t> asyncSteps{ 0 }, headsAtTick{ 0 }, headsAtJoin{ 0 }, headDelayNs{ 0 }, headDelayMaxNs{ 0 }, joinList4Waits{ 0 }, joinList4Ns{ 0 };
				std::atomic<std::uint64_t> stepPauses{ 0 }, stepResumeWaits{ 0 }, stepResumeNs{ 0 }, playerRagdolls{ 0 }, flipsAtJoin{ 0 };
				// The housekeeping round robin's FaceGen case put off to the join beside a tail.
				std::atomic<std::uint64_t> faceGenDeferred{ 0 }, faceGenAtJoin{ 0 };
			};
			Stats g_stats;
			std::atomic<std::uint64_t> g_releaseNs{ 0 }, g_lastWriterEndNs{ 0 };



			bool OnMainThread() { return ::FrameAnchors::IsMainThread(); }

			/** @brief The calling thread's slot in Skyrim's TLS, or null before it has one. */
			std::byte* EngineTls()
			{
				static const DWORD index = [] {
					const auto base = REL::Module::get().base();
					const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
					const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
					const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_TLS];
					const auto* tls = reinterpret_cast<const IMAGE_TLS_DIRECTORY64*>(base + dir.VirtualAddress);
					return *reinterpret_cast<const DWORD*>(tls->AddressOfIndex);
				}();
				auto** slots = reinterpret_cast<std::byte**>(__readgsqword(0x58));
				return slots ? slots[index] : nullptr;
			}

			/**
			* @brief The main thread runs a job's body as a job thread would: its stage events go to set 0. TLS +0x880 is the thread's set
			* (1 on the main thread), so the jobs' own SetJobTaskEvent calls signal what the job threads would have.
			*/
			class AsJobThread
			{
			public:
				AsJobThread()
				{
					if (auto* tls = EngineTls()) {
						set = reinterpret_cast<std::uint32_t*>(tls + 0x880);
						saved = std::exchange(*set, 0u);
					}
				}
				~AsJobThread()
				{
					if (set)
						*set = saved;
				}
				AsJobThread(const AsJobThread&) = delete;
				AsJobThread& operator=(const AsJobThread&) = delete;

			private:
				std::uint32_t* set = nullptr;
				std::uint32_t saved = 0;
			};

			/** @brief The serving thread finished its lists: its work-done event (ServingThread +0x60, SE and AE) is set. */
			bool Finished()
			{
				auto* serving = RE::JobListManager::ServingThread::GetSingleton();
				if (!serving)
					return true;
				const auto done = *reinterpret_cast<HANDLE*>(reinterpret_cast<std::uintptr_t>(serving) + 0x60);
				return ::WaitForSingleObject(done, 0) == WAIT_OBJECT_0;
			}

			/** @brief A tail writer's span: it waits while a read window is open, and the window waits for it. Host threads. */
			class WriterScope
			{
			public:
				WriterScope()
				{
					if (t_writerDepth++ != 0 || !g_outstanding.load(std::memory_order_acquire) || OnMainThread())
						return;
					std::uint64_t start = 0;
					std::uint32_t site = 0;
					for (auto s = g_gate.load(std::memory_order_acquire);;) {
						if (s & kOpen) {
							if (!start) {
								start = Util::SteadyNowNs();
								site = g_openSite.load(std::memory_order_relaxed);
								g_stats.writerWaits.fetch_add(1, std::memory_order_relaxed);
								g_stats.siteWriterWaits[site].fetch_add(1, std::memory_order_relaxed);
							}
							g_gate.wait(s, std::memory_order_acquire);
							s = g_gate.load(std::memory_order_acquire);
							continue;
						}
						if (g_gate.compare_exchange_weak(s, s + 1, std::memory_order_acq_rel, std::memory_order_acquire))
							break;
					}
					if (start) {
						const auto waited = Util::SteadyNowNs() - start;
						g_stats.writerWaitNs.fetch_add(waited, std::memory_order_relaxed);
						g_stats.siteWriterWaitNs[site].fetch_add(waited, std::memory_order_relaxed);
					}
					g_stats.writers.fetch_add(1, std::memory_order_relaxed);
					t_counted = true;
				}
				~WriterScope()
				{
					if (--t_writerDepth != 0)
						return;
					if (t_counted) {
						t_counted = false;
						g_lastWriterEndNs.store(Util::SteadyNowNs(), std::memory_order_relaxed);
						const auto s = g_gate.fetch_sub(1, std::memory_order_acq_rel) - 1;
						if ((s & kOpen) && (s & kCountMask) == 0)
							g_gate.notify_all();
					}
					// Outside the span: a reader of what the writer wrote does not hold the read window.
					if (g_afterWriter)
						g_afterWriter();
				}
				WriterScope(const WriterScope&) = delete;
				WriterScope& operator=(const WriterScope&) = delete;
			};

			/**
			* @brief Where the main thread opens a read window: only where another plugin writes engine state the tail reads (U1,
			* snapsim-design.md section 9; chainhooks.md).
			*/
			enum class WindowSite : std::uint32_t
			{
				Entry,        // Main::Update's entry to its stage reset: CBPC's bone writes
				TempEffects,  // the temp effects call (AE +0x8E6, 1.7.104 +0x8F8) to the capture: HDT-SMP's bone writes at +0x9DC come before the capture
				Epilogue      // Main::Update's last call (AE +0xC37, 1.7.104 +0xC49) to its return: IED's and SDS's actor 3D writes at the epilogue (+0xC3C, +0xC4E)
			};
			constexpr const char* kSiteNames[] = { "entry", "temp effects", "epilogue" };

			// The plugins' windows, while one is loaded. Without them CBPC's and HDT-SMP's bone writes would race the capture, and IED's and
			// SDS's node writes would race the tail's world pass.
			struct PluginWindows
			{
				bool cbpc = false, smp = false, epilogue = false;
			};
			const PluginWindows& Plugins()
			{
				static const PluginWindows windows = [] {
					PluginWindows out;
					out.cbpc = Compat::IsLoaded(Compat::Mod::Cbpc);
					out.smp = Compat::IsLoaded(Compat::Mod::HdtSmp);
					const bool ied = Compat::IsLoaded(Compat::Mod::ImmersiveEquipmentDisplays), sds = Compat::IsLoaded(Compat::Mod::SimpleDualSheath);
					out.epilogue = ied || sds;
					std::string list;
					const auto add = [&](bool a_on, std::string_view a_text) {
						if (a_on)
							list += fmt::format("{}{}", list.empty() ? "" : "; ", a_text);
					};
					add(out.cbpc, "CBPC's at Main::Update's entry");
					add(out.smp, "HDT-SMP's from the temp effects call to the capture");
					add(out.epilogue, fmt::format("{}'s at Main::Update's epilogue", ied && sds ? "Immersive Equipment Displays' and Simple Dual Sheath" : ied ? "Immersive Equipment Displays" : "Simple Dual Sheath"));
					logger::info("[Lane] read windows: {}", list.empty() ? "none" : list);
					return out;
				}();
				return windows;
			}

			/**
			* @brief Main thread: a plugin's read window opens; it waits for the writers in flight. Nothing opens while no tail runs or the
			* site's plugin is not loaded. Returns the id of the window open on return (this one, or one already open), or 0.
			*/
			std::uint32_t OpenWindow(WindowSite a_site)
			{
				if (!g_outstanding.load(std::memory_order_acquire) || !OnMainThread())
					return 0;
				const auto& plugins = Plugins();
				if (a_site == WindowSite::Entry ? !plugins.cbpc : a_site == WindowSite::TempEffects ? !plugins.smp : !plugins.epilogue)
					return 0;
				auto s = g_gate.load(std::memory_order_acquire);
				if (s & kOpen)
					return s & kIdMask;
				g_nextNumber = (g_nextNumber + kNumberOne) & kNumberMask;
				if (!g_nextNumber)
					g_nextNumber = kNumberOne;
				const std::uint32_t id = kOpen | g_nextNumber;
				const auto site = static_cast<std::uint32_t>(a_site);
				g_openSite.store(site, std::memory_order_relaxed);
				// Only the main thread opens, so the window is still closed here; writers may come and go.
				while (!g_gate.compare_exchange_weak(s, (s & kCountMask) | id, std::memory_order_acq_rel, std::memory_order_acquire)) {}
				s = (s & kCountMask) | id;
				g_stats.windows.fetch_add(1, std::memory_order_relaxed);
				g_stats.siteWindows[site].fetch_add(1, std::memory_order_relaxed);
				if (!(s & kCountMask)) {
					g_reading.store(true, std::memory_order_release);
					return id;
				}
				const auto start = Util::SteadyNowNs();
				g_stats.windowWaits.fetch_add(1, std::memory_order_relaxed);
				g_stats.siteWaits[site].fetch_add(1, std::memory_order_relaxed);
				// The last writer's end notifies while the window is open; a close of this window (CloseWindow) notifies too.
				while ((s & kIdMask) == id && (s & kCountMask)) {
					g_gate.wait(s, std::memory_order_acquire);
					s = g_gate.load(std::memory_order_acquire);
				}
				const auto waited = Util::SteadyNowNs() - start;
				g_stats.windowWaitNs.fetch_add(waited, std::memory_order_relaxed);
				g_stats.siteWaitNs[site].fetch_add(waited, std::memory_order_relaxed);
				Util::AtomicMax(g_stats.windowWaitMaxNs, waited);
				if ((s & kIdMask) != id)
					return 0;
				g_reading.store(true, std::memory_order_release);
				return id;
			}

			/**
			* @brief Any thread: the read window closes (a_id: only that window, 0: any); the waiting writers go on. Counts a breach if a
			* writer is inside.
			*/
			void CloseWindow(std::uint32_t a_id = 0)
			{
				auto s = g_gate.load(std::memory_order_acquire);
				do {
					if (!(s & kOpen) || (a_id && (s & kIdMask) != a_id))
						return;
				} while (!g_gate.compare_exchange_weak(s, s & kCountMask, std::memory_order_acq_rel, std::memory_order_acquire));
				g_reading.store(false, std::memory_order_release);
				if (s & kCountMask)
					g_stats.windowBreaches.fetch_add(1, std::memory_order_relaxed);
				g_gate.notify_all();
			}

			bool WindowOpen() { return (g_gate.load(std::memory_order_acquire) & kOpen) != 0; }

			// ---- the frame-delta reads inside the tail ----
			//
			// The tail's code reads BSTimer.delta, Main::QFrameAnimTime and the Havok world's frame delta and step time live (rw-b5b 3.5,
			// and the CS_SIM_LANE_WATCH watch). Each read, `movss` or `subss xmmN, [rip+global]`, becomes a jump to a cave: on any thread but the
			// main one, while an overlapped step runs, it reads the lane step's copy; otherwise the global. Main-only passes
			// write their own deltas into the globals while the tail runs (their UpdateTimeManager calls bhkWorld::SetFrameDelta too).
			enum Copy : std::uint32_t
			{
				kDeltaCopy,
				kAnimCopy,
				kHavokCopy,
				kStepCopy,
				kStepSizeCopy,  // async only
				kCopies
			};
			struct CaveState
			{
				std::uint32_t mainThread = 0;  // +0
				std::uint32_t laneOn = 0;      // +4
				float copies[kCopies]{};       // +8: delta, QFrameAnimTime, the Havok frame delta, the Havok step time, its step size
			};
			CaveState g_cave;
			std::uint32_t g_cavesPatched = 0;

			struct ReadSite
			{
				int se, ae;              // the function
				std::uint32_t limit;     // bytes scanned from its start
				Copy copy;               // the global it reads
				std::uint32_t expected;  // reads of the global in that range, SE and AE alike
			};
			// The read sites in AE and SE (rw-b5c.md, race 5).
			constexpr std::array<ReadSite, 9> kReadSites{ {
				{ 18716, 19206, 0x40, kAnimCopy, 1 },    // UpdateParticleSystemManagerJob (Particles, list 5)
				{ 40367, 41381, 0x200, kDeltaCopy, 1 },  // the actor world pass job's body (Non render-safe AI, list 6)
				{ 26417, 26998, 0x180, kDeltaCopy, 2 },  // BSFaceGenNiNode's update (heads, inside the world pass)
				{ 18467, 18898, 0x80, kDeltaCopy, 1 },   // the references' movement (Ref movement, list 5)
				{ 42527, 43690, 0x240, kDeltaCopy, 1 },  // the ragdoll controller's sync (lists 4 and 6)
				{ 38459, 39457, 0xE0, kDeltaCopy, 4 },   // Actor::UpdateNonRenderSafe's movement helper (Non render-safe AI, list 6)
				{ 77036, 78910, 0x60, kHavokCopy, 1 },   // bhkBlendCollisionObject::Func43, the keyframed bodies' drive (the world pass)
				{ 76268, 78100, 0x340, kStepCopy, 1 },   // a keyframed body's move to its node (the world pass): velocity over the step time
				{ 29618, 30450, 0x80, kDeltaCopy, 1 },   // the path manager's timer (Path update, list 5): subss
			} };

			// Async (havokasync.md): the step itself and Cell animations run beside main passes, whose UpdateTimeManager rewrites the Havok
			// time globals and QFrameAnimTime. Patched only with async; a count that differs is fatal.
			struct AsyncReadSite
			{
				int se, ae;
				std::uint32_t limitSe, limitAe;  // the function's length
				Copy copy;
				std::uint32_t expectedSe, expectedAe;
			};
			constexpr std::array<AsyncReadSite, 3> kAsyncReadSites{ {
				{ 76018, 77851, 0x671, 0x82E, kStepCopy, 4, 4 },      // the step (bhkWorld slot 0x32): the time it advances
				{ 76018, 77851, 0x671, 0x82E, kStepSizeCopy, 5, 6 },  // and its psi-step size (one of them an addss)
				{ 38111, 39067, 0xC0, 0xC0, kAnimCopy, 1, 1 },        // Cell animations' QFrameAnimTime argument
			} };

			/** @brief `movss`, `addss` or `subss xmmN, [rip+disp32]` at a_at, reading a_global: its length (8 or 9), else 0. */
			std::uint32_t ReadsGlobal(std::uintptr_t a_at, const void* a_global)
			{
				const auto* b = reinterpret_cast<const std::uint8_t*>(a_at);
				if (b[0] != 0xF3)
					return 0;
				std::uint32_t i = 1;
				if ((b[i] & 0xF0) == 0x40) {
					if (b[i] & 0x0B)  // only REX.R (the register) may be set
						return 0;
					++i;
				}
				if (b[i] != 0x0F || (b[i + 1] != 0x10 && b[i + 1] != 0x58 && b[i + 1] != 0x5C) || (b[i + 2] & 0xC7) != 0x05)
					return 0;
				const auto length = i + 7;
				const auto target = a_at + length + static_cast<std::intptr_t>(*reinterpret_cast<const std::int32_t*>(a_at + i + 3));
				return target == reinterpret_cast<std::uintptr_t>(a_global) ? length : 0;
			}

			/** @brief The cave for one read: the copy or the global into the same register, then back after the read. */
			std::vector<std::uint8_t> CaveCode(std::uintptr_t a_site, std::uint32_t a_length, Copy a_copy, const void* a_global)
			{
				const auto* b = reinterpret_cast<const std::uint8_t*>(a_site);
				const bool rex = b[1] != 0x0F;
				const std::uint8_t opcode = b[rex ? 3 : 2];
				const std::uint8_t modrm = b[rex ? 4 : 3];
				std::vector<std::uint8_t> c;
				const auto imm64 = [&](std::uint64_t a_value) {
					for (int i = 0; i < 8; ++i)
						c.push_back(static_cast<std::uint8_t>(a_value >> (i * 8)));
				};
				c.insert(c.end(), { 0x50, 0x51, 0x9C });  // push rax; push rcx; pushfq
				c.insert(c.end(), { 0x48, 0xB9 });        // mov rcx, &g_cave
				imm64(reinterpret_cast<std::uint64_t>(&g_cave));
				c.insert(c.end(), { 0x83, 0x79, 0x04, 0x00 });  // cmp dword [rcx+4], 0
				c.insert(c.end(), { 0x74, 0x00 });              // je global
				const auto je1 = c.size() - 1;
				c.insert(c.end(), { 0x65, 0x8B, 0x04, 0x25, 0x48, 0x00, 0x00, 0x00 });  // mov eax, gs:[0x48]: the thread's id
				c.insert(c.end(), { 0x3B, 0x01 });                                    // cmp eax, [rcx]
				c.insert(c.end(), { 0x74, 0x00 });                                    // je global
				const auto je2 = c.size() - 1;
				c.insert(c.end(), { 0x48, 0x8D, 0x41, static_cast<std::uint8_t>(8 + 4 * a_copy) });  // lea rax, [rcx+copy]
				c.insert(c.end(), { 0xEB, 0x00 });                                                    // jmp load
				const auto jmp = c.size() - 1;
				const auto global = c.size();
				c.insert(c.end(), { 0x48, 0xB8 });  // mov rax, &global
				imm64(reinterpret_cast<std::uint64_t>(a_global));
				const auto load = c.size();
				c.push_back(0x9D);  // popfq
				c.push_back(0xF3);
				if (rex)
					c.push_back(b[1]);
				c.insert(c.end(), { 0x0F, opcode, static_cast<std::uint8_t>(modrm & 0x38) });  // movss or subss xmmN, [rax]
				c.insert(c.end(), { 0x59, 0x58 });                                          // pop rcx; pop rax
				c.insert(c.end(), { 0xFF, 0x25, 0x00, 0x00, 0x00, 0x00 });                  // jmp [rip]
				imm64(a_site + a_length);
				c[je1] = static_cast<std::uint8_t>(global - (je1 + 1));
				c[je2] = static_cast<std::uint8_t>(global - (je2 + 1));
				c[jmp] = static_cast<std::uint8_t>(load - (jmp + 1));
				return c;
			}

			/**
			* @brief Another plugin's patch in a function whose reads differ in count: a jump from its entry, or a call or jump inside the
			* scanned range, to another module's code. 0 when there is none, which makes the difference a real mismatch.
			*/
			std::uintptr_t ForeignPatch(std::uintptr_t a_start, std::uint32_t a_limit)
			{
				namespace Check = RenderGraph::Engine::CodeCheck;
				if (Check::StartsWithHook(a_start) && !Check::InModule(Check::FollowJumps(a_start), Check::OwnModule()))
					return a_start;
				return Check::ForeignBranchIn(a_start, a_start + a_limit);
			}

			/**
			* @brief Finds every read and checks the counts, then patches. A count that differs where another plugin patched the function
			* leaves the tail unoverlapped (a frame-delta read) or turns async off (a time read of the async step); without such a patch it
			* is fatal. Plugin load, main thread.
			*/
			bool PatchReads(const void* a_delta, const void* a_anim, const void* a_havok, const void* a_step, const void* a_stepSize)
			{
				struct Found
				{
					std::uintptr_t at;
					std::uint32_t length;
					Copy copy;
					const void* global;
				};
				std::vector<Found> found;
				const auto globalOf = [&](Copy a_copy) -> const void* {
					return a_copy == kDeltaCopy ? a_delta : a_copy == kAnimCopy ? a_anim :
					                                    a_copy == kHavokCopy    ? a_havok :
					                                    a_copy == kStepCopy     ? a_step :
					                                                              a_stepSize;
				};
				for (const auto& site : kReadSites) {
					const auto start = REL::RelocationID(site.se, site.ae).address();
					const void* global = globalOf(site.copy);
					std::uint32_t count = 0;
					for (std::uint32_t off = 0; off < site.limit; ++off)
						if (const auto length = ReadsGlobal(start + off, global)) {
							found.push_back({ start + off, length, site.copy, global });
							++count;
							off += length - 1;
						}
					if (count != site.expected) {
						const auto id = REL::Module::IsAE() ? site.ae : site.se;
						if (const auto patch = ForeignPatch(start, site.limit)) {
							logger::warn("[Lane] tail: function {} has {} reads of its frame-delta global, not {}: {} patched it at +{:#x}; the lane step is joined inside the lane pass",
								id, count, site.expected, RenderGraph::Engine::CodeCheck::ModuleName(patch == start ? start : RenderGraph::Engine::CodeCheck::BranchTarget(patch)), patch - start);
							return false;
						}
						RenderGraph::Fatal("simulation lane", fmt::format("function {} at {:#x} has {} reads of its frame-delta global, not {}, and no plugin's hook is in it; this is not the engine's code",
																  id, RenderGraph::Engine::CodeCheck::Offset(start), count, site.expected));
					}
				}
				if (g_async) {
					const auto before = found.size();
					for (const auto& site : kAsyncReadSites) {
						const auto start = REL::RelocationID(site.se, site.ae).address();
						const auto limit = REL::Module::IsAE() ? site.limitAe : site.limitSe;
						const auto expected = REL::Module::IsAE() ? site.expectedAe : site.expectedSe;
						const void* global = globalOf(site.copy);
						std::uint32_t count = 0;
						for (std::uint32_t off = 0; off < limit; ++off)
							if (const auto length = ReadsGlobal(start + off, global)) {
								found.push_back({ start + off, length, site.copy, global });
								++count;
								off += length - 1;
							}
						if (count != expected) {
							const auto id = REL::Module::IsAE() ? site.ae : site.se;
							if (const auto patch = ForeignPatch(start, limit)) {
								logger::warn("[Lane] tail: function {} has {} reads of its time global, not {}: {} patched it at +{:#x}; async acts as queue", id, count, expected,
									RenderGraph::Engine::CodeCheck::ModuleName(patch == start ? start : RenderGraph::Engine::CodeCheck::BranchTarget(patch)), patch - start);
								g_async = false;
								break;
							}
							RenderGraph::Fatal("simulation lane", fmt::format("function {} at {:#x} has {} reads of its time global, not {}, and no plugin's hook is in it; this is not the engine's code",
																	  id, RenderGraph::Engine::CodeCheck::Offset(start), count, expected));
						}
					}
					if (!g_async)
						found.resize(before);
				}
				static SKSE::Trampoline trampoline("CS simulation lane tail");
				trampoline.create(found.size() * 96);
				for (const auto& read : found) {
					// With the Havok input set, the keyframed drive (SE 76268 / AE 78100) runs on the stepping thread with the step's own time.
					// Async steps in the tail, beside main passes that rewrite the global: it reads the lane step's copy there too.
					if (read.copy == kStepCopy && Physics::QueueOn() && !g_async)
						continue;
					const auto code = CaveCode(read.at, read.length, read.copy, read.global);
					auto* cave = static_cast<std::uint8_t*>(trampoline.allocate(code.size()));
					std::memcpy(cave, code.data(), code.size());
					const auto rel = reinterpret_cast<std::intptr_t>(cave) - static_cast<std::intptr_t>(read.at + 5);
					if (rel < INT32_MIN || rel > INT32_MAX) {
						logger::error("[Lane] tail: a cave is out of a jump's reach; the lane is not overlapped");
						return false;
					}
					std::array<std::uint8_t, 9> patch{ 0xE9, 0, 0, 0, 0, 0x90, 0x90, 0x90, 0x90 };
					const auto rel32 = static_cast<std::int32_t>(rel);
					std::memcpy(patch.data() + 1, &rel32, 4);
					REL::safe_write(read.at, patch.data(), read.length);
					++g_cavesPatched;
				}
				return true;
			}
		}

		// ---- the player's main iteration ----

		// The foot IK raycast DB (BGSFootIkRaycastInterfaceDB; its pointer is SE 514961 / AE 401101). It keeps one 0x38-byte entry per
		// actor: the handle at +0x08, a free mark at +0x2E and at +0x30 the "foot IK holds the height" flag. The foot IK's ground
		// raycasts set the flag during the actor's animation update. While it is set, the movement's bhkCharacterMoveFinishEvent handler
		// (SE 0x140731a50 / AE 0x1407c8ca0) keeps the location's z instead of taking the controller's, and the 3D update's root motion
		// (SE 0x1407314a0 / AE 0x1407c8560) adds the animation's motion instead of easing toward the controller. The Player animation job
		// (SE 38099 / AE 39055) clears every flag (SE 0x1404e83d0 / AE 0x140542e40) right before the player's animation, so the player's
		// movement and 3D update always read the flag its last animation set.
		// Decoupled, the player's animation runs on the main thread every pass. The player's part of the clear runs with it
		// (PlayerMovementAndAnimation), and the job's clear on a lane step leaves the player's flag alone (FootIk::Clear). The job's clear
		// would otherwise reach the player between its animation and its next movement and 3D update.
		namespace FootIk
		{
			std::atomic<std::uint32_t> g_playerHandle{ 0 };

			/** @brief The player's flag in the DB, or null when the player has no entry. */
			std::uint8_t* PlayerFlag()
			{
				const auto handle = g_playerHandle.load(std::memory_order_relaxed);
				auto* db = *reinterpret_cast<std::uint8_t**>(REL::RelocationID(514961, 401101).address());
				if (!db || !handle)
					return nullptr;
				auto* entries = *reinterpret_cast<std::uint8_t**>(db + 0x40);
				const auto count = *reinterpret_cast<std::uint32_t*>(db + 0x50);
				for (std::uint32_t i = 0; i < count; ++i) {
					auto* entry = entries + i * 0x38;
					if (entry[0x2E] == 0 && *reinterpret_cast<std::uint32_t*>(entry + 0x08) == handle)
						return entry + 0x30;
				}
				return nullptr;
			}

			/** @brief The Player animation job's clear (SE 38099 / AE 39055 +0xB). Decoupled, the player's flag is kept. Job thread. */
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
			// The Player animation job: the player's part of the foot IK clear, then the job's tail call (SE 40358 / AE 41371): the graph
			// update and the pose, with its own gate.
			FootIk::g_playerHandle.store(player->GetHandle().native_handle(), std::memory_order_relaxed);
			if (auto* flag = FootIk::PlayerFlag())
				*flag = 0;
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
			// The Havok split's input set keeps the step's time inputs for its step's start.
			Physics::OnLaneStepTime();
			Tail::g_laneGame = game;
			Tail::g_laneReal = real;
			// The overlapped step's copies for its tail's reads: main-only passes write their own deltas while it runs.
			if (g_overlapPass) {
				Tail::g_cave.copies[Tail::kDeltaCopy] = game;
				Tail::g_cave.copies[Tail::kAnimCopy] = game;
				Tail::g_cave.copies[Tail::kHavokCopy] = g_havokFrameDelta ? *g_havokFrameDelta : game;
				Tail::g_cave.copies[Tail::kStepCopy] = g_havokFrameDelta ? g_havokFrameDelta[-1] : game;
				Tail::g_cave.copies[Tail::kStepSizeCopy] = g_havokFrameDelta ? g_havokFrameDelta[1] : game;
				Tail::g_cave.laneOn = 1;
				// Async: this step's Havok step runs in the tail.
				const bool async = Tail::g_async && Physics::AsyncOn();
				if (async) {
					auto* player = RE::PlayerCharacter::GetSingleton();
					Tail::g_playerHandle = player ? player->GetHandle().native_handle() : 0;
				}
				Tail::g_stepAsync.store(async, std::memory_order_release);
				Tail::g_step.store(true, std::memory_order_release);
			}
		}

		/** @brief Back to the main iteration's time. Main thread, after the frame-job wait (nothing else runs). */
		void LeaveLaneTime()
		{
			*g_delta = g_pass.mainGame;
			*g_realDelta = g_pass.mainReal;
			*g_frameAnimTime = g_pass.mainGame;
		}

		// ---- the overlapped tail's hooks and join ----
		namespace Tail
		{
			/**
			* @brief A job of lists 5-7 that does not run beside the main thread in an overlapped step: the head jobs (Garbage, Ref movement,
			* Havok reset) ran on the main thread at list 4's end, Poll controls is the main thread's every pass, and the rest wait for the
			* join. Host threads.
			*
			* Some jobs set the calling thread's render-unsafe bit (TLS +0x688) in the engine's mask around their body, then put it back as
			* it was: Post process and IO on every runtime, and Garbage on AE 1.7.104. On the main thread that is the main thread's bit.
			* Only the main thread clears that bit (native: the seal's SideEffects::AfterGroup, before the frame-job wait), so the put-back
			* never races a clear. While such a job runs, other threads queue their scene changes, as beside a job thread in vanilla.
			*/
			template <Job J>
			struct JobStub
			{
				static void thunk(void* a_data)
				{
					const bool defer = J >= kVmRenderSafe ? g_stepAsync.load(std::memory_order_acquire) :
					                                        g_step.load(std::memory_order_acquire);
					if (defer) {
						g_deferred[J].fetch_add(1, std::memory_order_acq_rel);
						g_skipped[J].fetch_add(1, std::memory_order_relaxed);
						return;
					}
					func(a_data);
				}
				static inline REL::Relocation<decltype(thunk)> func;
			};

			/** @brief List 4's end (SE 38120 / AE 39076, the serving thread): in an overlapped step, the main thread runs the head jobs first. */
			struct ListFourEnd
			{
				static void thunk(void* a_data)
				{
					if (g_step.load(std::memory_order_acquire)) {
						g_list4DoneNs.store(Util::SteadyNowNs(), std::memory_order_relaxed);
						g_list4Done.store(1, std::memory_order_release);
						g_list4Done.notify_all();
						// Async: the main thread runs the head jobs at its next tick or join.
						g_headDone.wait(0, std::memory_order_acquire);
					}
					func(a_data);
				}
				static inline REL::Relocation<decltype(thunk)> func;
			};

			/** @brief Non render-safe AI's ProcessLists call after its actor list (SE 40370 / AE 41384): at the join in an overlapped step. */
			struct NrsProcessLists
			{
				static void thunk(RE::ProcessLists* a_lists, float a_delta)
				{
					if (g_step.load(std::memory_order_acquire)) {
						g_aiDelta = a_delta;
						g_aiPending.store(true, std::memory_order_release);
						return;
					}
					func(a_lists, a_delta);
				}
				static inline REL::Relocation<decltype(thunk)> func;
			};

			/** @brief Non render-safe AI's Main::PostAIJobUpdate (SE 35586 / AE 36592): queued 3D attaches, grass, the task queue. At the join. */
			struct NrsPostAi
			{
				static void thunk(RE::Main* a_main)
				{
					if (g_step.load(std::memory_order_acquire)) {
						g_postAiPending.store(true, std::memory_order_release);
						return;
					}
					func(a_main);
				}
				static inline REL::Relocation<decltype(thunk)> func;
			};

			/** @brief A tail writer CS's capture reads: Particles (SE 38132 / AE 39088), Animated cell object update (SE 38143 / AE 39100). */
			template <int N>
			struct WriterJob
			{
				static void thunk(void* a_data)
				{
					const WriterScope scope;
					func(a_data);
				}
				static inline REL::Relocation<decltype(thunk)> func;
			};

			/** @brief The per-actor world pass job of Non render-safe AI (SE 40430 / AE 41446): one actor's world, bodies, face and lights. */
			struct ActorJob
			{
				static void thunk(std::uint32_t a_handle)
				{
					const WriterScope scope;
					func(a_handle);
				}
				static inline REL::Relocation<decltype(thunk)> func;
			};

			/** @brief Takes a writer span's count back for the Cell animations job after the step proper: waits while a read window is open. */
			void ResumeCellWriter()
			{
				std::uint64_t start = 0;
				for (auto s = g_gate.load(std::memory_order_acquire);;) {
					if (s & kOpen) {
						if (!start) {
							start = Util::SteadyNowNs();
							g_stats.stepResumeWaits.fetch_add(1, std::memory_order_relaxed);
						}
						g_gate.wait(s, std::memory_order_acquire);
						s = g_gate.load(std::memory_order_acquire);
						continue;
					}
					if (g_gate.compare_exchange_weak(s, s + 1, std::memory_order_acq_rel, std::memory_order_acquire))
						break;
				}
				if (start)
					g_stats.stepResumeNs.fetch_add(Util::SteadyNowNs() - start, std::memory_order_relaxed);
			}

			/**
			* @brief Async: the Cell animations job (SE 38111 / AE 39067), list 4's first row after its sync. Reaching it releases the lane
			* pass (its rows before are done) and starts the tail; the step waits for Physics' start rule, then the job runs as a gated
			* writer whose span lets go during the step proper.
			*/
			struct CellAnimations
			{
				static void thunk(void* a_data)
				{
					if (!g_stepAsync.load(std::memory_order_acquire)) {
						func(a_data);
						return;
					}
					g_releaseNs.store(Util::SteadyNowNs(), std::memory_order_relaxed);
					g_lastWriterEndNs.store(0, std::memory_order_relaxed);
					// Before the release: this job's writer span and the main thread's next pass must see the tail outstanding.
					g_outstanding.store(true, std::memory_order_release);
					if (g_watch.armed) {
						g_watch.windows.fetch_add(1, std::memory_order_relaxed);
						g_watch.window.store(true, std::memory_order_release);
					}
					g_preStep.store(1, std::memory_order_release);
					g_preStep.notify_all();
					Physics::StepWindowOpen();
					g_stats.asyncSteps.fetch_add(1, std::memory_order_relaxed);
					{
						const WriterScope scope;
						g_cellScope.store(t_counted ? 1 : 0, std::memory_order_release);
						func(a_data);
						// The step proper ended inside the job, or the job ran no step: the span's count is held again before it ends.
						if (g_cellScope.exchange(0, std::memory_order_acq_rel) == 2)
							ResumeCellWriter();
					}
					Physics::StepWindowClose();
				}
				static inline REL::Relocation<decltype(thunk)> func;
			};

			/**
			* @brief Async: one actor's Ragdoll post physics (SE 40431 / AE 41447, by handle), a gated writer of its 3D root. The player's
			* waits for the join: the main thread's Player3D writes the player's 3D beside the tail.
			*/
			struct RagdollActor
			{
				static std::uintptr_t thunk(std::uintptr_t a_handle, std::uintptr_t a_b, std::uintptr_t a_c, std::uintptr_t a_d)
				{
					if (!g_stepAsync.load(std::memory_order_acquire))
						return func(a_handle, a_b, a_c, a_d);
					if (g_playerHandle && static_cast<std::uint32_t>(a_handle) == g_playerHandle) {
						g_playerRagdollPending.store(true, std::memory_order_release);
						return 0;
					}
					const WriterScope scope;
					return func(a_handle, a_b, a_c, a_d);
				}
				static inline REL::Relocation<decltype(thunk)> func;
			};

			/** @brief The save queue's entry count (BGSSaveLoadManager +0x3B8 AE / +0x370 SE is the queue; its count at +0x50). */
			bool SaveOrLoadQueued()
			{
				auto* manager = RE::BGSSaveLoadManager::GetSingleton();
				if (!manager)
					return false;
				return *reinterpret_cast<const std::uint32_t*>(reinterpret_cast<std::uintptr_t>(manager) + REL::Relocate(0x3C0, 0x408)) != 0;
			}

			/**
			* @brief The player's queued move (queuedTargetLoc.isValid) or go-to-jail flag, which ProcessQueuedMove (AE 40438)
			* acts on. PlayerCharacter grew by 8 bytes before them on AE 1.7.104.
			*/
			bool MoveQueued()
			{
				const auto* player = RE::PlayerCharacter::GetSingleton();
				if (!player)
					return false;
				const auto base = reinterpret_cast<std::uintptr_t>(player);
				return *reinterpret_cast<const std::uint8_t*>(base + Util::VersionedRelocation::Select(0x682, 0x68A, 0x692)) != 0 ||
				       (*reinterpret_cast<const std::uint8_t*>(base + Util::VersionedRelocation::Select(0xBDC, 0xBE4, 0xBEC)) & 0x40) != 0;
			}

			/**
			* @brief At a pass's start: whether the pass needs the engine to itself. A paused pass runs Papyrus, the task queues and the
			* garbage collector inline; a save, a load or a queued move (a cell change) reads or replaces what the tail writes.
			*/
			bool SpecialPass()
			{
				const auto* ui = RE::UI::GetSingleton();
				const auto* main = RE::Main::GetSingleton();
				if (!ui || !main || ui->numPausesGame != 0 || main->GetRuntimeData().freezeTime)
					return true;
				static const auto* loading = reinterpret_cast<const std::uint8_t*>(REL::RelocationID(514186, 400336).address());
				return *loading != 0 || SaveOrLoadQueued() || MoveQueued();
			}
		}

		/** @brief The sync point: a lane step's jobs, task pool and SKSE tasks ran. Plugins do their NPC work here. Main thread. */
		void SyncPoint(bool a_decoupled, float a_game, float a_real)
		{
			++g_steps;
			++g_npcGeneration;
			// The step's writers are done: free's structure jobs walk the scene here, and the simulation publication seals their records.
			Snapshot::CopyGroup::RunAtSyncPoint();
			Simulation::Publication::Seal(a_game, a_real);
			if (auto* messaging = SKSE::GetMessagingInterface()) {
				SimulationStepPublished message;
				message.decoupled = a_decoupled ? 1 : 0;
				message.step = g_steps;
				message.seconds = a_game;
				message.realSeconds = a_real;
				messaging->Dispatch(kSimulationStepPublished, &message, sizeof(message), nullptr);
				g_messages.fetch_add(1, std::memory_order_relaxed);
			}
		}

		namespace Tail
		{
			enum class JoinReason
			{
				LanePass,  // the next lane pass's start
				Done,      // a pass's start found the tail done
				Special,   // a pass that needs the engine to itself
				Idle,      // a tick whose idle callbacks were skipped too long, or that found the tail done
				Other      // a test command, a mounted player, a mode change, a pause
			};

			/**
			* @brief Main thread, async: list 4 ended in the tail and the serving thread waits at its end. The head jobs run in their place
			* (before list 5), with the lane step's time and on set 0, as a lane pass runs them; then list 5 starts.
			*/
			void RunHead(bool a_atJoin)
			{
				if (g_headRun || !g_list4Done.load(std::memory_order_acquire))
					return;
				g_headRun = true;
				const auto start = Util::SteadyNowNs();
				{
					const AsJobThread asJob;
					const float mainGame = *g_delta, mainReal = *g_realDelta, mainAnim = *g_frameAnimTime;
					*g_delta = g_laneGame;
					*g_realDelta = g_laneReal;
					*g_frameAnimTime = g_laneGame;
					JobStub<kGarbage>::func(nullptr);
					JobStub<kRefMovement>::func(nullptr);
					JobStub<kHavokReset>::func(nullptr);
					*g_delta = mainGame;
					*g_realDelta = mainReal;
					*g_frameAnimTime = mainAnim;
				}
				const auto end = Util::SteadyNowNs();
				g_stats.headNs.fetch_add(end - start, std::memory_order_relaxed);
				(a_atJoin ? g_stats.headsAtJoin : g_stats.headsAtTick).fetch_add(1, std::memory_order_relaxed);
				if (const auto done = g_list4DoneNs.load(std::memory_order_relaxed); done && start > done) {
					g_stats.headDelayNs.fetch_add(start - done, std::memory_order_relaxed);
					Util::AtomicMax(g_stats.headDelayMaxNs, start - done);
				}
				g_headDone.store(1, std::memory_order_release);
				g_headDone.notify_all();
			}

			void RunOwedFaceGen();

			/** @brief Main thread: waits for lists 5-7, then runs the deferred jobs in the lists' order with the step's time, then the sync point. */
			void Join(JoinReason a_reason)
			{
				if (!g_outstanding.load(std::memory_order_acquire) || !OnMainThread())
					return;
				const auto start = Util::SteadyNowNs();
				const bool waited = !Finished();
				const bool async = g_stepAsync.load(std::memory_order_acquire);
				if (async) {
					// The tail's Cell animations writer waits while a read window is open, and its step for a player phase: neither may hold
					// the join. Then list 4's end needs the head jobs.
					CloseWindow();
					Physics::JoinBegin();
					if (!g_list4Done.load(std::memory_order_acquire)) {
						const auto list4 = Util::SteadyNowNs();
						g_list4Done.wait(0, std::memory_order_acquire);
						g_stats.joinList4Waits.fetch_add(1, std::memory_order_relaxed);
						g_stats.joinList4Ns.fetch_add(Util::SteadyNowNs() - list4, std::memory_order_relaxed);
					}
					RunHead(true);
				}
				RenderGraph::Engine::MainTick::WaitForFrameJobsOriginal();
				if (async)
					Physics::JoinEnd();
				const auto joined = Util::SteadyNowNs();
				// The tail's last writer ended before the join; how long the tail ran after the lane pass released it.
				if (const auto release = g_releaseNs.load(std::memory_order_relaxed)) {
					const auto end = std::max(g_lastWriterEndNs.load(std::memory_order_relaxed), release);
					g_stats.tailNs.fetch_add(end - release, std::memory_order_relaxed);
					Util::AtomicMax(g_stats.tailMaxNs, end - release);
				}
				CloseWindow();
				g_outstanding.store(false, std::memory_order_release);
				g_step.store(false, std::memory_order_release);
				g_list4Done.store(0, std::memory_order_relaxed);
				g_headDone.store(0, std::memory_order_relaxed);
				g_preStep.store(0, std::memory_order_relaxed);
				g_headRun = false;
				g_stepAsync.store(false, std::memory_order_release);
				g_cave.laneOn = 0;
				g_watch.window.store(false, std::memory_order_release);
				{
					// The deferred jobs run as the job threads would have: the lane step's time in the globals, their events on set 0.
					const AsJobThread asJob;
					const float mainGame = *g_delta, mainReal = *g_realDelta, mainAnim = *g_frameAnimTime;
					*g_delta = g_laneGame;
					*g_realDelta = g_laneReal;
					*g_frameAnimTime = g_laneGame;
					// Async: what waited from list 4, in its order: the collision damage drain (Cell animations' end), the player's Ragdoll post
					// physics, VM render-safe, IO.
					if (async)
						Physics::AtJoin();
					if (g_playerRagdollPending.exchange(false, std::memory_order_acq_rel)) {
						RagdollActor::func(g_playerHandle, 0, 0, 0);
						g_stats.playerRagdolls.fetch_add(1, std::memory_order_relaxed);
					}
					if (const auto call = g_afterRagdolls.exchange(nullptr, std::memory_order_acq_rel))
						call(g_afterRagdollsArg.load(std::memory_order_relaxed));
					for (auto n = g_deferred[kVmRenderSafe].exchange(0); n; --n)
						JobStub<kVmRenderSafe>::func(nullptr);
					for (auto n = g_deferred[kIo].exchange(0); n; --n)
						JobStub<kIo>::func(nullptr);
					if (g_aiPending.exchange(false, std::memory_order_acq_rel)) {
						using Counter = void (*)(RE::ProcessLists*, bool);
						static const auto counter = Fn<Counter>(40365, 41379);
						auto* lists = RE::ProcessLists::GetSingleton();
						counter(lists, true);
						// The lane step's delta, which the job passes: it read the global after the lane pass put the main pass's back.
						NrsProcessLists::func(lists, g_laneGame);
						counter(lists, false);
					}
					if (g_postAiPending.exchange(false, std::memory_order_acq_rel))
						NrsPostAi::func(RE::Main::GetSingleton());
					for (auto n = g_deferred[kPostProcess].exchange(0); n; --n)
						JobStub<kPostProcess>::func(nullptr);
					g_deferred[kPollControls].store(0);
					for (auto n = g_deferred[kFaceMorphing].exchange(0); n; --n)
						JobStub<kFaceMorphing>::func(nullptr);
					*g_delta = mainGame;
					*g_realDelta = mainReal;
					*g_frameAnimTime = mainAnim;
				}
				// The housekeeping round robin's FaceGen case, after face morphing, on the main thread as in vanilla.
				RunOwedFaceGen();
				// Sky, Shared particles, Update grass: on the main thread, as at every frame-job wait.
				Snapshot::SideEffects::AtFrameJobsJoined();
				{
					const AsJobThread asJob;
					for (auto n = g_deferred[kPostReset].exchange(0); n; --n)
						JobStub<kPostReset>::func(nullptr);
				}
				for (auto& count : g_deferred)
					count.store(0, std::memory_order_relaxed);
				// The tail's controllers (Cell animations) wrote the other texture transform buffer: the next pass's start flips to it.
				if (async) {
					g_flipOwed = true;
					g_stats.flipsAtJoin.fetch_add(1, std::memory_order_relaxed);
				}
				SyncPoint(true, g_laneGame, g_laneReal);
				const auto end = Util::SteadyNowNs();
				g_stats.joins.fetch_add(1, std::memory_order_relaxed);
				(a_reason == JoinReason::LanePass ? g_stats.joinsAtLane :
					a_reason == JoinReason::Done  ? g_stats.joinsDone :
					a_reason == JoinReason::Special ? g_stats.joinsSpecial :
					a_reason == JoinReason::Idle    ? g_stats.joinsIdle :
													  g_stats.joinsOther)
					.fetch_add(1, std::memory_order_relaxed);
				if (waited)
					g_stats.joinsWaited.fetch_add(1, std::memory_order_relaxed);
				g_stats.joinWaitNs.fetch_add(joined - start, std::memory_order_relaxed);
				g_stats.joinWorkNs.fetch_add(end - joined, std::memory_order_relaxed);
				if (!g_pass.active)
					g_chainDecoupled.store(false, std::memory_order_release);
			}

			/**
			* @brief The frame-job wait (MainTick). An overlapped lane pass waits only for list 4, runs the head jobs, and lets lists 5-7 go
			* on; a pass beside a tail does not wait. True when the engine's wait is not to run.
			*/
			bool WaitHook()
			{
				if (g_overlapPass && g_step.load(std::memory_order_acquire) && g_stepAsync.load(std::memory_order_acquire)) {
					// Async: only list 4's rows before Cell animations; Cell animations itself started the tail.
					const auto start = Util::SteadyNowNs();
					g_preStep.wait(0, std::memory_order_acquire);
					g_stats.list4WaitNs.fetch_add(Util::SteadyNowNs() - start, std::memory_order_relaxed);
					g_stats.steps.fetch_add(1, std::memory_order_relaxed);
					// At a capped rate list 4 may already have ended in the update-rate cap's wait.
					RunHead(false);
					return true;
				}
				if (g_overlapPass && g_step.load(std::memory_order_acquire)) {
					const auto start = Util::SteadyNowNs();
					g_list4Done.wait(0, std::memory_order_acquire);
					const auto list4 = Util::SteadyNowNs();
					{
						// Lists 4 is done and list 5 has not begun: the head jobs in their place, with the lane step's time still in the globals.
						const AsJobThread asJob;
						JobStub<kGarbage>::func(nullptr);
						JobStub<kRefMovement>::func(nullptr);
						JobStub<kHavokReset>::func(nullptr);
					}
					g_stats.list4WaitNs.fetch_add(list4 - start, std::memory_order_relaxed);
					g_stats.headNs.fetch_add(Util::SteadyNowNs() - list4, std::memory_order_relaxed);
					g_stats.steps.fetch_add(1, std::memory_order_relaxed);
					g_releaseNs.store(Util::SteadyNowNs(), std::memory_order_relaxed);
					g_lastWriterEndNs.store(0, std::memory_order_relaxed);
					// Before the release: a writer of list 5 must see the tail outstanding.
					g_outstanding.store(true, std::memory_order_release);
					if (g_watch.armed) {
						g_watch.windows.fetch_add(1, std::memory_order_relaxed);
						g_watch.window.store(true, std::memory_order_release);
					}
					g_headDone.store(1, std::memory_order_release);
					g_headDone.notify_all();
					return true;
				}
				if (g_outstanding.load(std::memory_order_acquire)) {
					// A pass beside the tail: nothing of its own to wait for. A paused pass here is a defect of the join rules: join.
					if (!g_pass.active)
						Join(JoinReason::Other);
					else if (g_stepAsync.load(std::memory_order_acquire))
						RunHead(false);
					return true;
				}
				return false;
			}

			bool Busy() { return g_outstanding.load(std::memory_order_acquire); }

			/**
			* @brief MainTick's idle join: when every pass steps the lane (a capped rate at the lane's), every tick has a tail beside it and
			* the idle callbacks would never run. Joins a done tail, or any tail when a_wait.
			*/
			bool IdleJoin(bool a_wait)
			{
				if (!g_outstanding.load(std::memory_order_acquire))
					return true;
				if (!a_wait && !Finished())
					return false;
				Join(JoinReason::Idle);
				return !g_outstanding.load(std::memory_order_acquire);
			}

			/**
			* @brief Main::Update itself (SE 35565 / AE 36564): a read window from its entry to its stage reset. Plugins that detour Main::Update's
			* entry run engine writes there before the body (CBPC writes its NPC physics bones, which the tail's world pass reads and writes):
			* the tail's writers wait for them.
			*/
			struct MainUpdate
			{
				static void thunk(RE::Main* a_main)
				{
					// Async: list 4 ended since the last tick; list 5 starts now rather than at the next tick or join.
					if (g_stepAsync.load(std::memory_order_acquire))
						RunHead(false);
					g_entryWindow = OpenWindow(WindowSite::Entry);
					func(a_main);
					// The epilogue's window ends with Main::Update: IED's and SDS's epilogue hooks are done.
					if (const auto id = std::exchange(g_epilogueWindow, 0u))
						CloseWindow(id);
				}
				static inline REL::Relocation<decltype(thunk)> func;
			};

			/**
			* @brief Main::Update's last call (SE 35565 +0x754 / AE 36564 +0xC37): the epilogue's read window opens after it. IED and SDS
			* jump from the epilogue (SE +0x759 / AE +0xC3C) to code that writes actor 3D (display, sheath and weapon nodes), after the
			* capture and beside a running tail: the tail's writers wait until Main::Update returns.
			*/
			struct LastCall
			{
				static void thunk(void* a_this)
				{
					func(a_this);
					g_epilogueWindow = OpenWindow(WindowSite::Epilogue);
				}
				static inline REL::Relocation<decltype(thunk)> func;
			};

			/** @brief Main::Update's stage event reset (SE 35565 +0x1E / AE 36564 +0x3E): kept from a tail that still waits on its events. */
			struct StageReset
			{
				static void thunk(void* a_stages)
				{
					// The entry's window ends at the body's first call: the plugins' entry work is done.
					if (const auto id = std::exchange(g_entryWindow, 0u))
						CloseWindow(id);
					g_stages = a_stages;
					g_resetSkipped = false;
					if (g_outstanding.load(std::memory_order_acquire)) {
						if (Finished())
							Join(JoinReason::Done);
						else if (SpecialPass())
							Join(JoinReason::Special);
						else {
							g_resetSkipped = true;
							g_stats.resetsSkipped.fetch_add(1, std::memory_order_relaxed);
							return;
						}
					}
					func(a_stages);
				}
				static inline REL::Relocation<decltype(thunk)> func;
			};

			/**
			* @brief Main::Update's test before its own UI pump (SE 35565 +0x5BA / AE 36564 +0xA7A, "frame jobs running"): beside a tail the
			* frame jobs run, but the UI job does not, so the main thread pumps.
			*/
			struct UiPumpGate
			{
				static bool thunk(std::uint32_t a_state)
				{
					if (a_state == 0 && g_outstanding.load(std::memory_order_acquire) && OnMainThread()) {
						g_stats.uiPumps.fetch_add(1, std::memory_order_relaxed);
						return false;
					}
					return func(a_state);
				}
				static inline REL::Relocation<decltype(thunk)> func;
			};

			// Main::UpdateHousekeeping runs one of seven cases per update, by this counter (AE 0x143187558, SE 0x142f26f58). Case 2 steps
			// the FaceGen manager (AE 0x14042b420 on BSFaceGenManager), the FaceGen DB's release queue, the background manager and the
			// model DB's two buckets.
			std::int32_t* g_housekeepingCase = nullptr;
			constexpr std::int32_t kFaceGenCase = 2;
			bool g_faceGenOwed = false;  // main thread

			/**
			* @brief Main::Update's housekeeping round robin (SE 35565 +0x44E / AE 36564 +0x7F6, SE 35568 / AE 36567): its rounds run on the
			* main thread beside nothing in vanilla. The FaceGen case races the tail's BSFaceGenNiNode updates (SE 26417 / AE 26998), so beside
			* a tail it runs at the join instead, after face morphing, and this update runs no case. The round robin keeps its order.
			*/
			struct Housekeeping
			{
				static void thunk(RE::Main* a_main)
				{
					if (g_housekeepingCase && *g_housekeepingCase == kFaceGenCase && g_outstanding.load(std::memory_order_acquire) && OnMainThread()) {
						g_faceGenOwed = true;
						*g_housekeepingCase = kFaceGenCase + 1;
						g_stats.faceGenDeferred.fetch_add(1, std::memory_order_relaxed);
						return;
					}
					func(a_main);
				}
				static inline REL::Relocation<decltype(thunk)> func;
			};

			/** @brief Main thread, at the join: the FaceGen case a pass beside the tail put off, with the round robin's counter kept. */
			void RunOwedFaceGen()
			{
				if (!std::exchange(g_faceGenOwed, false) || !g_housekeepingCase)
					return;
				const auto next = *g_housekeepingCase;
				*g_housekeepingCase = kFaceGenCase;
				Housekeeping::func(RE::Main::GetSingleton());
				*g_housekeepingCase = next;
				g_stats.faceGenAtJoin.fetch_add(1, std::memory_order_relaxed);
			}

			/** @brief The round robin's case counter, from its switch (`mov eax, [rip+d]; cmp eax, 6`), or null. */
			std::int32_t* FindHousekeepingCase(std::uintptr_t a_roundRobin)
			{
				const auto* b = reinterpret_cast<const std::uint8_t*>(a_roundRobin);
				for (std::uint32_t i = 0; i + 9 <= 0x100; ++i)
					if (b[i] == 0x8B && b[i + 1] == 0x05 && b[i + 6] == 0x83 && b[i + 7] == 0xF8 && b[i + 8] == 0x06)
						return reinterpret_cast<std::int32_t*>(a_roundRobin + i + 6 + *reinterpret_cast<const std::int32_t*>(a_roundRobin + i + 2));
				return nullptr;
			}

			std::string WriteCallers()
			{
				std::scoped_lock lock(g_writeCallersLock);
				std::string out;
				const auto base = REL::Module::get().base();
				for (const auto& [caller, count] : g_writeCallers) {
					const bool game = caller >= base && caller < base + 0x10000000;
					out += fmt::format("{}{:#x}{} x{}", out.empty() ? "; their callers: " : ", ", game ? caller - base + 0x140000000 : caller, game ? "" : " (not the game)", count);
				}
				return out;
			}

			/** @brief The read windows by site, for the sites that opened one. */
			std::string SiteWindows()
			{
				const auto& s = g_stats;
				std::string out;
				for (std::size_t i = 0; i < std::size(kSiteNames); ++i) {
					const auto windows = s.siteWindows[i].load();
					if (!windows)
						continue;
					out += fmt::format("{}{} {} (the main thread waited for writers {} times, {:.3f} ms in all; writers waited {} times, {:.3f} ms in all)",
						out.empty() ? "; read windows by site: " : ", ", kSiteNames[i], windows, s.siteWaits[i].load(), s.siteWaitNs[i].load() / 1e6,
						s.siteWriterWaits[i].load(), s.siteWriterWaitNs[i].load() / 1e6);
				}
				return out;
			}

			std::string StatsLine()
			{
				const auto& s = g_stats;
				const auto steps = (std::max<std::uint64_t>)(s.steps.load(), 1);
				const auto joins = (std::max<std::uint64_t>)(s.joins.load(), 1);
				const auto windows = (std::max<std::uint64_t>)(s.windows.load(), 1);
				std::string skipped;
				for (std::uint32_t j = 0; j < kJobs; ++j)
					skipped += fmt::format("{}{} {}", j ? ", " : "", kJobNames[j], g_skipped[j].load());
				return fmt::format(
					"[Lane] tail: {} overlapped steps ({} read patches); list 4 wait {:.3f} ms a step, head jobs {:.3f} ms; the tail ran {:.3f} ms a step after its release "
					"(at most {:.3f}); {} joins ({} at the lane pass, {} done at a pass start, {} special, {} for idle callbacks, {} other; {} waited), join wait {:.3f} ms, join work {:.3f} ms; "
					"{} stage resets kept; {} UI pumps on the main thread; read windows {} ({} waited, {:.4f} ms a window, at most {:.3f} ms); writers {} ({} waited, {:.3f} ms "
					"in all); writers inside a window {}; mounted joins {}; jobs deferred or skipped: {}; scene writes on other threads while reading: {} NPC roots, {} nodes "
					"(beside a tail, any time: {} NPC roots)",
					s.steps.load(), g_cavesPatched, s.list4WaitNs.load() / 1e6 / steps, s.headNs.load() / 1e6 / steps, s.tailNs.load() / 1e6 / steps, s.tailMaxNs.load() / 1e6,
					s.joins.load(), s.joinsAtLane.load(), s.joinsDone.load(), s.joinsSpecial.load(), s.joinsIdle.load(), s.joinsOther.load(), s.joinsWaited.load(), s.joinWaitNs.load() / 1e6 / joins,
					s.joinWorkNs.load() / 1e6 / joins, s.resetsSkipped.load(), s.uiPumps.load(), s.windows.load(), s.windowWaits.load(), s.windowWaitNs.load() / 1e6 / windows,
					s.windowWaitMaxNs.load() / 1e6, s.writers.load(), s.writerWaits.load(), s.writerWaitNs.load() / 1e6, s.windowBreaches.load(), s.mountedJoins.load(), skipped, g_npcRootWrites.load(), g_nodeWrites.load(),
					g_npcRootWritesBeside.load()) +
				       (g_async ? fmt::format("; async: {} steps, head jobs at a tick or pass start {} and at a join {} ({:.3f} ms after list 4's end on average, at most {:.3f}), joins that waited for "
											  "list 4 {} ({:.3f} ms), step proper outside the writer span {} times ({} waited {:.3f} ms to take it back), player ragdoll post physics at the join {}, "
											  "texture flips owed at the join {}",
									  s.asyncSteps.load(), s.headsAtTick.load(), s.headsAtJoin.load(),
									  s.headDelayNs.load() / 1e6 / (std::max<std::uint64_t>)(s.headsAtTick.load() + s.headsAtJoin.load(), 1), s.headDelayMaxNs.load() / 1e6,
									  s.joinList4Waits.load(), s.joinList4Ns.load() / 1e6, s.stepPauses.load(), s.stepResumeWaits.load(), s.stepResumeNs.load() / 1e6,
									  s.playerRagdolls.load(), s.flipsAtJoin.load()) :
								  std::string{}) +
				       fmt::format("; FaceGen housekeeping put off {}, run at the join {}", s.faceGenDeferred.load(), s.faceGenAtJoin.load()) + SiteWindows() + WriteCallers();
			}

			/** @brief Plugin load, after the lane's sites were checked: the job and call-site hooks and the read patches. False leaves the lane multiplexed. */
			constexpr int kMinCpus = 8;

			bool Install(std::uintptr_t a_mainUpdate)
			{
				// The caves compare thread ids directly. Install runs on the main thread.
				g_cave.mainThread = ::GetCurrentThreadId();
				// With few CPUs the tail takes them from the main, render and copy group threads, and the main rate falls (rw-b5c.md, 4 CPUs:
				// 84-87 against 112 main iterations a second at 80 bandits). Below 8 the lane stays multiplexed.
				DWORD_PTR processMask = 0, systemMask = 0;
				const auto cpus = ::GetProcessAffinityMask(::GetCurrentProcess(), &processMask, &systemMask) ? std::popcount(static_cast<std::uint64_t>(processMask)) : 0;
				if (cpus < kMinCpus) {
					logger::info("[Lane] tail: {} CPUs (fewer than {}); the lane step is joined inside the lane pass", cpus, kMinCpus);
					return false;
				}
				if (!RenderGraph::Engine::Native::Requested()) {
					logger::info("[Lane] tail: not native; the lane step is joined inside the lane pass (the engine's render reads what lists 5-7 write)");
					return false;
				}
				namespace Check = RenderGraph::Engine::CodeCheck;
				// The Havok world's frame delta: the global SetFrameDelta (SE 76017 / AE 77850) stores first. Its code starts movaps xmm3,xmm0;
				// xorps xmm2,xmm2; movss [rip+d],xmm3. A plugin's detour there moved those bytes, so the tail is not overlapped.
				const auto setFrameDelta = REL::RelocationID(76017, 77850).address();
				static constexpr std::uint8_t kHead[] = { 0x0F, 0x28, 0xD8, 0x0F, 0x57, 0xD2, 0xF3, 0x0F, 0x11, 0x1D };
				if (std::memcmp(reinterpret_cast<const void*>(setFrameDelta), kHead, sizeof(kHead)) != 0 && Check::StartsWithHook(setFrameDelta)) {
					logger::warn("[Lane] tail: bhkWorld::SetFrameDelta is hooked by {}; the lane step is joined inside the lane pass", Check::ModuleName(setFrameDelta));
					return false;
				}
				Check::RequireBytes("simulation lane", "bhkWorld::SetFrameDelta", setFrameDelta, kHead);
				g_havokFrameDelta = reinterpret_cast<float*>(setFrameDelta + 14 + *reinterpret_cast<const std::int32_t*>(setFrameDelta + 10));
				// Every call site first. Each thunk calls whatever its call held: the engine's function or another plugin's hook.
				const auto at = [](int a_seFn, std::ptrdiff_t a_seOff, int a_aeFn, std::ptrdiff_t a_aeOff) { return At(a_seFn, a_seOff, a_aeFn, a_aeOff); };
				const auto reset = a_mainUpdate + REL::Relocate(0x1E, 0x3E);
				const auto uiGate = InMainUpdate(0x5BA, 0xA7A, 0xA8C);
				const auto nrsLists = at(38133, 0x177, 39089, 0x18F);
				const auto nrsPostAi = at(38133, 0x1C5, 39089, 0x1DD);
				const auto housekeeping = InMainUpdate(0x44E, 0x7F6, 0x808);
				Check::RequireChainedCall("simulation lane", "Main::Update's stage reset", reset, REL::RelocationID(68163, 69510).address());
				Check::RequireChainedCall("simulation lane", "Main::Update's UI gate", uiGate, REL::RelocationID(34551, 35406).address());
				Check::RequireChainedCall("simulation lane", "Non render-safe AI's lists", nrsLists, REL::RelocationID(40370, 41384).address());
				Check::RequireChainedCall("simulation lane", "Non render-safe AI's post AI", nrsPostAi, REL::RelocationID(35586, 36592).address());
				Check::RequireChainedCall("simulation lane", "Main::Update's housekeeping", housekeeping, REL::RelocationID(35568, 36567).address());
				const auto lastCall = InMainUpdate(0x754, 0xC37, 0xC49);
				Check::RequireChainedCall("simulation lane", "Main::Update's last call", lastCall, REL::RelocationID(100571, 107306).address());
				// Async (havokasync.md) needs Main::Update's TexcoordOffset flip (SE +0x210 / AE +0x227, `xor dword [rip+d], 1` under the
				// unpaused test) to be CS's: the tail's controllers pick the buffer to write from the index, beside the passes that flip it.
				// A plugin's patch over it keeps the flip the engine's, and async acts as queue.
				g_async = Physics::QueueOn();
				const auto flip = a_mainUpdate + REL::Relocate(0x210, 0x227);
				if (g_async) {
					const auto* b = reinterpret_cast<const std::uint8_t*>(flip);
					const auto target = flip + 7 + *reinterpret_cast<const std::int32_t*>(flip + 2);
					if (b[0] != 0x83 || b[1] != 0x35 || b[6] != 0x01 ||
						target != reinterpret_cast<std::uintptr_t>(&RE::BSShaderManager::State::GetSingleton().textureTransformCurrentBuffer)) {
						if (const auto patch = Check::ForeignBranchIn(flip - 4, flip + 7)) {
							logger::warn("[Lane] tail: Main::Update's texture transform flip at {:#x} is patched by {}; async acts as queue", Check::Offset(flip),
								Check::ModuleName(Check::BranchTarget(patch)));
							g_async = false;
						} else
							RenderGraph::Fatal("simulation lane", fmt::format("Main::Update's texture transform flip at {:#x} is not the engine's code and no plugin's hook covers it",
																	  Check::Offset(flip)));
					}
				}
				// The step time is SetFrameDelta's other store, just below the frame delta (AE 0x14202c688 / 0x14202c68c, SE 0x141e083a8 / ac),
				// and the psi-step size just above it (AE 0x14202c690, SE 0x141e083b0).
				if (!PatchReads(g_delta, g_frameAnimTime, g_havokFrameDelta, g_havokFrameDelta - 1, g_havokFrameDelta + 1))
					return false;
				stl::write_thunk_call<StageReset>(reset);
				stl::write_thunk_call<UiPumpGate>(uiGate);
				stl::write_thunk_call<NrsProcessLists>(nrsLists);
				stl::write_thunk_call<NrsPostAi>(nrsPostAi);
				// The engine's round robin, which a plugin's hook at the call site calls on to.
				g_housekeepingCase = FindHousekeepingCase(REL::RelocationID(35568, 36567).address());
				if (!g_housekeepingCase)
					logger::warn("[Lane] tail: the housekeeping round robin's case counter was not found; its FaceGen case runs beside the tail");
				stl::write_thunk_call<Housekeeping>(housekeeping);
				// Installed before the plugins are known; the window opens only while IED or SDS is loaded.
				stl::write_thunk_call<LastCall>(lastCall);
				bool ok = true;
				const auto detour = [&]<class T>(T*, REL::RelocationID a_id) {
					stl::detour_thunk<T>(a_id);
					ok = ok && T::func.address() != 0;
				};
				detour(static_cast<ListFourEnd*>(nullptr), REL::RelocationID(38120, 39076));
				detour(static_cast<JobStub<kGarbage>*>(nullptr), REL::RelocationID(38121, 39077));
				detour(static_cast<JobStub<kRefMovement>*>(nullptr), REL::RelocationID(38122, 39078));
				detour(static_cast<JobStub<kHavokReset>*>(nullptr), REL::RelocationID(38129, 39085));
				detour(static_cast<JobStub<kPollControls>*>(nullptr), REL::RelocationID(38135, 39091));
				detour(static_cast<JobStub<kPostProcess>*>(nullptr), REL::RelocationID(38136, 39092));
				detour(static_cast<JobStub<kFaceMorphing>*>(nullptr), REL::RelocationID(38139, 39096));
				detour(static_cast<JobStub<kPostReset>*>(nullptr), REL::RelocationID(38142, 39099));
				detour(static_cast<WriterJob<0>*>(nullptr), REL::RelocationID(38132, 39088));
				detour(static_cast<WriterJob<1>*>(nullptr), REL::RelocationID(38143, 39100));
				detour(static_cast<ActorJob*>(nullptr), REL::RelocationID(40430, 41446));
				detour(static_cast<MainUpdate*>(nullptr), REL::RelocationID(35565, 36564));
				if (!ok)
					RenderGraph::Fatal("simulation lane", "a job of the overlapped tail could not be detoured after its call sites were patched");
				if (g_async) {
					detour(static_cast<CellAnimations*>(nullptr), REL::RelocationID(38111, 39067));
					detour(static_cast<RagdollActor*>(nullptr), REL::RelocationID(40431, 41447));
					detour(static_cast<JobStub<kVmRenderSafe>*>(nullptr), REL::RelocationID(38117, 39073));
					detour(static_cast<JobStub<kIo>*>(nullptr), REL::RelocationID(38128, 39084));
					if (!ok)
						RenderGraph::Fatal("simulation lane", "a job of the asynchronous Havok step could not be detoured after the tail's reads were patched");
					static constexpr std::uint8_t kNops[7] = { 0x0F, 0x1F, 0x80, 0x00, 0x00, 0x00, 0x00 };
					REL::safe_write(flip, kNops, sizeof(kNops));
					g_flipPatched = true;
					logger::info("[Lane] tail: async: the Havok step, Ragdoll post physics and list 4's later rows run in the tail; VM render-safe and IO at the join");
				}
				RenderGraph::Engine::MainTick::SetWaitHook(&WaitHook, &Busy, &IdleJoin);
				::Testing::RegisterExitReport([] { logger::info("{}", StatsLine()); });
				logger::info("[Lane] tail: lists 5-7 of a decoupled lane step run beside the main passes that follow; {} frame-delta reads patched", g_cavesPatched);
				return true;
			}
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
			g_pass.cpuAtBegin = FrameTiming::ThreadCpuMs(FrameTiming::Thread::Main);
			g_pass.waitAtBegin = FrameTiming::TotalWaitMs();
			g_pass.mainGame = *g_delta;
			g_pass.mainReal = *g_realDelta;
			g_mainSeconds.store(g_pass.mainGame, std::memory_order_relaxed);
			g_pass.decoupled = g_available && GetMode() == Mode::Decoupled;
			g_overlapPass = false;
			if (!g_pass.decoupled) {
				// The engine's own flip, every unpaused pass, where CS took it over.
				if (Tail::g_flipPatched)
					RE::BSShaderManager::State::GetSingleton().textureTransformCurrentBuffer ^= 1u;
				// Main::Update or CS flipped the buffer this pass.
				g_textureFlips.fetch_add(1, std::memory_order_release);
				// The mode changed while a tail ran: the lockstep pass runs every hook through, beside nothing.
				Tail::Join(Tail::JoinReason::Other);
				if (Tail::g_resetSkipped && Tail::g_stages) {
					Tail::StageReset::func(Tail::g_stages);
					Tail::g_resetSkipped = false;
				}
				g_chainDecoupled.store(false, std::memory_order_release);
				g_accGame = g_accReal = 0.0f;
				g_phase = 0.0f;
				g_pass.lane = true;
				g_pass.laneGame = g_pass.mainGame;
				g_pass.laneReal = g_pass.mainReal;
				return;
			}
			g_accGame += g_pass.mainGame;
			g_accReal += g_pass.mainReal;
			const float period = 1.0f / static_cast<float>(GetRate());
			// The pass's own delta is the best guess of its length: it steps when its end is nearer the grid point than the next pass's.
			g_phase += g_pass.mainReal;
			g_pass.lane = g_phase + 0.5f * g_pass.mainReal >= period || g_accReal >= kForceStepSeconds;
			if (g_pass.lane) {
				// After a long pass the grid does not catch up with a burst of steps: at most half a period stays owed.
				g_phase = std::clamp(g_phase - period, -0.5f * period, 0.5f * period);
			}
			g_mainOnly = !g_pass.lane;
			g_overlapPass = g_pass.lane && Tail::g_available;
			g_chainDecoupled.store(true, std::memory_order_release);
			// Main::Update flipped the texture transforms' buffer (SE +0x210 / AE +0x227); keep it unless a lane step wrote the other one.
			// Where CS took the flip over (async), it flips here once a lane step's controllers wrote the other buffer.
			if (Tail::g_flipPatched) {
				if (std::exchange(g_flipOwed, false)) {
					RE::BSShaderManager::State::GetSingleton().textureTransformCurrentBuffer ^= 1u;
					++g_textureStep;
					g_textureFlips.fetch_add(1, std::memory_order_release);
				}
			} else if (g_flipOwed) {
				g_flipOwed = false;
				++g_textureStep;
				g_textureFlips.fetch_add(1, std::memory_order_release);
			} else {
				RE::BSShaderManager::State::GetSingleton().textureTransformCurrentBuffer ^= 1u;
				g_flipsUndone.fetch_add(1, std::memory_order_relaxed);
			}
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
				// A lane pass: the last step's tail joined, and the stage events reset if this pass's start kept them for it.
				Tail::Join(Tail::JoinReason::LanePass);
				if (Tail::g_resetSkipped && Tail::g_stages) {
					Tail::StageReset::func(Tail::g_stages);
					Tail::g_resetSkipped = false;
				}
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
				UpdatePlayerOriginal(g_pass.main);
				const auto moveBegin = std::chrono::steady_clock::now();
				PlayerMovementAndAnimation();
				Physics::FrontEnd();
				g_pass.playerMs = std::chrono::duration<double, std::milli>(moveBegin - playerBegin).count();
				g_pass.moveAnimMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - moveBegin).count();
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
					const auto begin = std::chrono::steady_clock::now();
					func(a_main);
					if (g_pass.active)
						g_pass.playerMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count();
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
				// Async: the player phase does not run beside the tail's Havok step, and the step waits for it.
				Physics::FrontBegin();
				func(a_main);
				PlayerMovementAndAnimation();
				Physics::FrontEnd();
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
				if (g_watch.armed && g_pass.active && g_pass.lane && !g_overlapPass) {
					g_watch.windows.fetch_add(1, std::memory_order_relaxed);
					g_watch.window.store(true, std::memory_order_release);
				}
				g_pass.jobWaitBegin = std::chrono::steady_clock::now();
				if (g_pass.active && g_pass.decoupled)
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
			if (!Tail::g_outstanding.load(std::memory_order_acquire))
				g_watch.window.store(false, std::memory_order_release);
			// The capture closed HDT-SMP's window; this is the fallback.
			Tail::CloseWindow();
			if (!g_pass.active)
				return;
			// The watch arms once the game has run a while: every engine and host thread exists by then.
			if (g_watch.on && !g_watch.armed && g_totalPasses.load(std::memory_order_relaxed) >= 2000)
				ArmDeltaWatch();
			if (g_pass.decoupled) {
				if (g_pass.lane)
					LeaveLaneTime();
				// A rider's 3D follows its mount's, which the tail's world pass updates: join first.
				if (Tail::g_outstanding.load(std::memory_order_acquire)) {
					if (auto* player = RE::PlayerCharacter::GetSingleton(); player && player->IsOnMount()) {
						Tail::g_stats.mountedJoins.fetch_add(1, std::memory_order_relaxed);
						Tail::Join(Tail::JoinReason::Other);
					}
				}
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
			const auto now = std::chrono::steady_clock::now();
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
				// The step's controllers (list 4) wrote the other texture transform buffer: the next pass flips to it. An async step's run
				// in the tail: its join owes the flip.
				if (!Tail::g_stepAsync.load(std::memory_order_acquire))
					g_flipOwed = true;
				w.laneGame += g_pass.laneGame;
				w.laneReal += g_pass.laneReal;
				g_totalLane.fetch_add(1, std::memory_order_relaxed);
				// The sync point, unless the step's tail still runs: then its join is.
				if (!Tail::g_outstanding.load(std::memory_order_acquire))
					SyncPoint(g_pass.decoupled, g_pass.laneGame, g_pass.laneReal);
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

		/** @brief CS_SIM_LANE, a test override of the menu's mode: lockstep or decoupled. Any other value is fatal. */
		Mode ModeFromEnvironment(Mode a_fallback)
		{
			const auto value = Switches::Value("CS_SIM_LANE");
			if (value.empty())
				return a_fallback;
			if (value != "lockstep" && value != "decoupled")
				RenderGraph::Fatal("simulation lane", fmt::format("CS_SIM_LANE={} is not lockstep or decoupled", value));
			static std::once_flag logged;
			std::call_once(logged, [&] { logger::info("[Lane] CS_SIM_LANE={} overrides the menu's mode", value); });
			return value == "lockstep" ? Mode::Lockstep : Mode::Decoupled;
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
		// CS_SIM_LANE_RATE, a test override of the menu's rate.
		if (const auto value = Switches::Value("CS_SIM_LANE_RATE"); !value.empty()) {
			a_rate = static_cast<std::uint32_t>(std::strtoul(std::string(value).c_str(), nullptr, 10));
			static std::once_flag logged;
			std::call_once(logged, [&] { logger::info("[Lane] CS_SIM_LANE_RATE={} overrides the menu's rate", value); });
		}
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

	void BeforePresent()
	{
		if (!g_pass.active || !g_pass.lane || RenderGraph::Engine::Native::Active() || !::FrameAnchors::IsMainThread())
			return;
		// SetJobTaskEvent (SE 68165 / AE 69514) on the main thread sets its own set's event: 1:9, as Main::DrawFrame does after the present.
		using SetJobTaskEvent = void (*)(std::uint32_t);
		static const auto setEvent = Fn<SetJobTaskEvent>(68165, 69514);
		setEvent(9);
		g_earlyStage9.fetch_add(1, std::memory_order_relaxed);
	}

	bool MainOnlyPass() noexcept
	{
		return g_mainOnly;
	}

	bool MainPollsInput() noexcept
	{
		return g_mainOnly || (g_pass.active && g_overlapPass);
	}

	bool TailOutstanding() noexcept
	{
		return Tail::g_outstanding.load(std::memory_order_acquire);
	}

	void JoinTail()
	{
		Tail::Join(Tail::JoinReason::Other);
	}

	void StepProperBegins() noexcept
	{
		int held = 1;
		if (!Tail::g_cellScope.compare_exchange_strong(held, 2, std::memory_order_acq_rel))
			return;
		// The step writes only Havok state: the Cell animations job's writer span lets the read window open while it runs.
		const auto s = Tail::g_gate.fetch_sub(1, std::memory_order_acq_rel) - 1;
		if ((s & Tail::kOpen) && (s & Tail::kCountMask) == 0)
			Tail::g_gate.notify_all();
		Tail::g_stats.stepPauses.fetch_add(1, std::memory_order_relaxed);
	}

	void StepProperEnds() noexcept
	{
		int paused = 2;
		if (Tail::g_cellScope.compare_exchange_strong(paused, 1, std::memory_order_acq_rel))
			Tail::ResumeCellWriter();
	}

	bool DeferAfterRagdolls(void (*a_call)(void*), void* a_arg) noexcept
	{
		if (!Tail::g_stepAsync.load(std::memory_order_acquire) || Tail::OnMainThread())
			return false;
		Tail::g_afterRagdollsArg.store(a_arg, std::memory_order_relaxed);
		Tail::g_afterRagdolls.store(a_call, std::memory_order_release);
		return true;
	}

	void CaptureBegins()
	{
		Tail::CloseWindow();
	}

	void SetAfterWriter(void (*a_callback)())
	{
		Tail::g_afterWriter = a_callback;
	}

	bool InWriter() noexcept
	{
		return Tail::t_writerDepth != 0;
	}

	void NoteSceneWrite(bool a_npcRoot, std::uintptr_t a_caller) noexcept
	{
		if (!Tail::g_outstanding.load(std::memory_order_relaxed) || Tail::OnMainThread())
			return;
		if (a_npcRoot)
			Tail::g_npcRootWritesBeside.fetch_add(1, std::memory_order_relaxed);
		if (!Tail::g_reading.load(std::memory_order_acquire))
			return;
		(a_npcRoot ? Tail::g_npcRootWrites : Tail::g_nodeWrites).fetch_add(1, std::memory_order_relaxed);
		std::scoped_lock lock(Tail::g_writeCallersLock);
		++Tail::g_writeCallers[a_caller];
	}

	std::uint64_t TextureStep() noexcept
	{
		if (!g_available || GetMode() != Mode::Decoupled)
			return ++g_textureStep;
		return g_textureStep;
	}

	std::uint64_t TextureFlips() noexcept
	{
		return g_textureFlips.load(std::memory_order_acquire);
	}

	std::uint64_t NpcGeneration() noexcept
	{
		if (!g_available || GetMode() != Mode::Decoupled)
			return ++g_npcGeneration;
		return g_npcGeneration;
	}

#if !defined(CS_RELEASE_PROFILE)
	/**
	* @brief CS_TEST_CHAIN_HOOK=1: a stand-in for another plugin's call-site hooks, written before the lane's own. It hooks Main::Update's
	* stage reset (a tail site, native) and its temp effects call (a lane site, every mode) and counts its calls; the lane's thunks
	* must call through it. Test builds only.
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
		g_delta = reinterpret_cast<float*>(REL::RelocationID(523660, 410199).address());
		g_realDelta = reinterpret_cast<float*>(REL::RelocationID(523661, 410200).address());
		g_frameAnimTime = reinterpret_cast<float*>(REL::RelocationID(516940, 403447).address());
		g_complex = reinterpret_cast<std::uint32_t*>(REL::RelocationID(516932, 403438).address());
		SetMode(GetMode());
		SetRate(GetRate());
		// The sites, struct offsets and job lists were compared on every runtime (docs/development/plans/lane17104.md for AE 1.7.104).
		if (!Util::Runtime::Gate("simulation lane", Util::Runtime::kAll))
			return;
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
		// Main::Update: SE 35565, AE 36564 (rw-b5.md, section 2, the call-site table).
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
		// Decoupled, the main thread runs the player's parts by calling the engine's functions directly.
		for (const auto& site : { playerAnim, playerMove, player3D, playerEquips })
			Check::NoteSkippedHook("simulation lane", site.name, site.at, "in the frame jobs while decoupled, where the main thread calls the engine's function instead",
				"runs only in lockstep");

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
		if (!RenderGraph::Engine::MainTick::AddFirst("the simulation lane's sync point", AtFrameJobsJoined)) {
			logger::error("[Lane] the frame-job wait is not hooked; the lane stays in lockstep");
			return;
		}
		g_available = true;
		::Testing::RegisterExitReport([] { logger::info("{}", StatsLine()); });
		Tail::g_available = Tail::Install(REL::RelocationID(35565, 36564).address());
		logger::info("[Lane] installed: {} at {} Hz; Main::Update split into the main iteration and the lane step (hooks pass through in lockstep); "
					 "steps on a fixed grid",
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
		return fmt::format("[Lane] totals: {} passes, {} lane steps, {} main-only; {} lane call sites skipped, {} player parts skipped in the frame jobs, {} step messages sent, {} texture transform flips undone, {} presents released stage 9 early",
			g_totalPasses.load(), g_totalLane.load(), g_totalMainOnly.load(), g_skips.load(), g_chainSkips.load(), g_messages.load(), g_flipsUndone.load(), g_earlyStage9.load()) +
		       (g_probing ? fmt::format("; hits: {} on the player, {} on others, {} by the player, {} by projectiles", g_hitProbe.onPlayer.load(), g_hitProbe.onNpcs.load(),
										g_hitProbe.byPlayer.load(), g_hitProbe.byProjectile.load()) :
							"");
	}
}
