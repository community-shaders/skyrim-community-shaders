// The simulation lane's overlapped tail: its state, the frame jobs' and Main::Update's hooks that defer or gate the tail's
// work, the join, and the tail's install. The read windows are in LaneWindows.cpp, the frame-delta read caves in
// LaneTailReads.cpp.

#include "Simulation/Lane.h"
#include "Simulation/LaneInternal.h"
#include "Simulation/Physics.h"

#include "RenderGraph/Engine/MainTick.h"
#include "RenderGraph/Engine/CodeCheck.h"
#include "RenderGraph/Fatal.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/Engine/Native/Native.h"
#include "Snapshot/SideEffects.h"
#include "Testing/Testing.h"
#include "Utils/AtomicStats.h"
#include "Utils/VersionedRelocation.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>

namespace Simulation::Lane
{
	namespace detail
	{
		// ---- the overlapped tail ----
		//
		// A decoupled lane pass returns from its frame-job wait once list 4 (the Havok step, ragdolls, Papyrus' render-safe pump, IO) is
		// done. Lists 5-7 then run on the host threads beside the main passes that follow, and the next lane pass joins them (the join
		// is the sync point). What runs beside the main thread is cut down to NPC work: the jobs with engine-wide effects run on the main
		// thread instead, at list 4's end (Garbage, Ref movement, Havok reset: their place in the lists) or at the join (Non render-safe
		// AI's ProcessLists and PostAIJobUpdate calls, Post process, Face morphing, Sky, Shared particles, Update grass, Post reset), and
		// Main::Update's entry flush of the Havok world's queued adds and removes waits for the join too (EntryBatchEnd), and so does Cell
		// animations' water collision update in an async step (WaterCollisions). The input is polled on the main thread every pass. CS
		// reads the simulation publication, not the tail's writes. The tail's
		// writers (the NPC world pass, particles, animated objects) wait only while a plugin's read window is open (CBPC and HDT-SMP
		// write the bones the world pass reads and writes, U1; IED and SDS write actor nodes at Main::Update's epilogue), and the window
		// waits for the writers in flight. The tail's reads of the frame-delta globals go to the lane step's copies.
		namespace Tail
		{
			bool g_available = false;                  // the hooks are in (native)
			std::atomic<bool> g_step{ false };         // the running lane step is overlapped: the job stubs defer, list 4's end waits
			std::atomic<bool> g_outstanding{ false };  // lists 5-7 run beside the main thread
			std::atomic<std::uint64_t> g_joins{ 0 };      // tails joined (TailJoins)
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
			std::array<std::atomic<std::uint64_t>, kJobs> g_skipped{};

			// Async (havokasync.md): the Havok step and the rest of list 4 from Cell animations on run in the tail too. The
			// lane pass waits only for list 4's rows before Cell animations; list 4's end then comes beside a main pass, and the main
			// thread runs the head jobs at its next tick or join. VM render-safe and IO wait for the join. Cell animations and each
			// actor's Ragdoll post physics are gated writers (the physics plugins' read windows), except the
			// step proper, which writes only Havok state.
			bool g_async = false;                       // the async hooks are in
			std::atomic<bool> g_stepAsync{ false };     // this overlapped step runs its Havok step in the tail
			// Cell animations' writer span: 1 holds a count, 2 let it go for the step proper.
			std::atomic<int> g_cellScope{ 0 };
			std::uint32_t g_playerHandle = 0;                   // the player's handle, for its Ragdoll post physics
			// Work a plugin moved from the tail's Ragdoll post physics to the join, after the player's (DeferAfterRagdolls).
			std::atomic<void (*)(void*)> g_afterRagdolls{ nullptr };
			std::atomic<void*> g_afterRagdollsArg{ nullptr };
			bool g_flipPatched = false;                         // Main::Update's TexcoordOffset flip is CS's (BeginPass, the join)

			Stats g_stats;
			std::atomic<std::uint64_t> g_releaseNs{ 0 }, g_lastWriterEndNs{ 0 };

			bool OnMainThread() { return ::FrameAnchors::IsMainThread(); }
		}
	}

	namespace detail::Tail
	{
		namespace
		{
			std::atomic<std::uint32_t> g_list4Done{ 0 }, g_headDone{ 0 };
			std::array<std::atomic<std::uint32_t>, kJobs> g_deferred{};
			// Non render-safe AI's two calls after its actor list.
			std::atomic<bool> g_aiPending{ false }, g_postAiPending{ false };
			float g_aiDelta = 0.0f;
			std::atomic<std::uint32_t> g_preStep{ 0 };  // Cell animations was reached: list 4's rows before it are done
			bool g_headRun = false;                     // main thread: this step's head jobs ran
			std::atomic<std::uint64_t> g_list4DoneNs{ 0 };
			std::atomic<bool> g_playerRagdollPending{ false };  // the player's Ragdoll post physics waits for the join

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
		}
	}

	namespace detail
	{
		namespace Tail
		{
			/** @brief The serving thread finished its lists: its work-done event (ServingThread +0x60, SE and AE) is set. */
			bool Finished()
			{
				auto* serving = RE::JobListManager::ServingThread::GetSingleton();
				if (!serving)
					return true;
				const auto done = *reinterpret_cast<HANDLE*>(reinterpret_cast<std::uintptr_t>(serving) + 0x60);
				return ::WaitForSingleObject(done, 0) == WAIT_OBJECT_0;
			}
		}
	}

	namespace detail::Tail
	{
		// ---- the overlapped tail's hooks and join ----
		namespace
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
		}
	}

	namespace detail
	{
		namespace Tail
		{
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
	}

	namespace detail::Tail
	{
		namespace
		{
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
			void RunOwedBatchEnds();
			void RunOwedWaterCollisions();
		}
	}

	namespace detail
	{
		namespace Tail
		{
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
				g_joins.fetch_add(1, std::memory_order_release);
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
				// The world's add and remove batch that passes beside the tail left open: flushed now, after the frame jobs.
				RunOwedBatchEnds();
				// The water collision update the tail left: after the batch ends, so no phantom it lists holds freed zones.
				RunOwedWaterCollisions();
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
		}
	}

	namespace detail::Tail
	{
		namespace
		{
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

			std::uint32_t g_batchEndsOwed = 0;  // main thread
			void* g_batchWorld = nullptr;       // main thread: the world those batches were begun on

			/**
			* @brief Main::Update's add and remove batch end at its entry (SE 35565 +0x90 / AE 36564 +0xAB, bhkWorld SE 76072 / AE 77906),
			* paired with the begin at +0x8E. It flushes the world's queued adds and removes (AE 77916-77920) under the world's write lock.
			* Cell animations reads bodies and the water phantoms' overlap lists outside that lock (the water collision update, AE 32089),
			* and vanilla never flushes beside it: the flush follows the frame-job wait. So a pass beside the tail leaves the batch open
			* and the join ends it, after the frame jobs. Meanwhile the main thread's adds and removes queue, and the tail's step flushes
			* the queued removes at its own start (AE 77851 +0x97), on its thread, before Cell animations goes on.
			*/
			struct EntryBatchEnd
			{
				static void thunk(void* a_world, bool a_flag)
				{
					if (a_world && !a_flag && g_outstanding.load(std::memory_order_acquire) && OnMainThread() && (!g_batchWorld || g_batchWorld == a_world)) {
						g_batchWorld = a_world;
						++g_batchEndsOwed;
						g_stats.batchEndsDeferred.fetch_add(1, std::memory_order_relaxed);
						return;
					}
					func(a_world, a_flag);
				}
				static inline REL::Relocation<decltype(thunk)> func;
			};

			/** @brief Main thread, at the join: the batch ends that passes beside the tail put off, the last of which flushes. */
			void RunOwedBatchEnds()
			{
				if (!g_batchEndsOwed)
					return;
				g_stats.batchEndsAtJoin.fetch_add(1, std::memory_order_relaxed);
				for (; g_batchEndsOwed; --g_batchEndsOwed)
					EntryBatchEnd::func(g_batchWorld, false);
				g_batchWorld = nullptr;
			}

			/**
			* @brief The water collision update (SE 31305 / AE 32089), from the TES cell update at the end of Cell animations (SE 13151 /
			* AE 13291). It walks the water phantoms listed with BGSWaterCollisionManager and, for each reference in their water, reads
			* the phantom's current zones (an ExtraWaterData's current array) and the reference's bodies, outside the world's lock. The
			* main thread changes all of that beside a tail: it adds and removes phantoms and bodies, flushes the world's batch, and
			* frees a cell's current array when the cell leaves the buffer (WaterCurrentsDelete). So in an async step the tail leaves
			* the update to the join, which runs it on the main thread after the batch ends, with the lane step's delta. Lists 5-7 then
			* see the water state of the step before, at most one lane step old.
			*/
			struct WaterCollisions
			{
				static void thunk(float a_delta)
				{
					if (g_stepAsync.load(std::memory_order_acquire) && !OnMainThread() && g_outstanding.load(std::memory_order_acquire)) {
						g_waterDelta.store(a_delta, std::memory_order_relaxed);
						g_waterOwed.store(true, std::memory_order_release);
						g_stats.waterDeferred.fetch_add(1, std::memory_order_relaxed);
						return;
					}
					func(a_delta);
				}
				static inline REL::Relocation<decltype(thunk)> func;
				static inline std::atomic<float> g_waterDelta{ 0.0f };
				static inline std::atomic<bool> g_waterOwed{ false };
			};

			/** @brief Main thread, at the join, after the batch ends: the water collision update the tail left, with the lane step's time. */
			void RunOwedWaterCollisions()
			{
				if (!WaterCollisions::g_waterOwed.exchange(false, std::memory_order_acq_rel))
					return;
				const float mainGame = *g_delta, mainReal = *g_realDelta, mainAnim = *g_frameAnimTime;
				*g_delta = g_laneGame;
				*g_realDelta = g_laneReal;
				*g_frameAnimTime = g_laneGame;
				WaterCollisions::func(WaterCollisions::g_waterDelta.load(std::memory_order_relaxed));
				*g_delta = mainGame;
				*g_realDelta = mainReal;
				*g_frameAnimTime = mainAnim;
				g_stats.waterAtJoin.fetch_add(1, std::memory_order_relaxed);
			}

			/**
			* @brief ExtraWaterData's deleting destructor (vtable slot 0), which frees its current array (BSCurrent::ActionArray). A water
			* phantom's node in BGSWaterCollisionManager's list keeps a pointer to the array it was given (+0x38; a bshkAutoWater's is a
			* cell's array), and nothing clears it: a cell leaves the exterior buffer and is destroyed (TES's buffer purge from
			* Main::Update, AE 13369 to the cell's destructor, AE 18877) while the phantom of a water reference in it is still in the world,
			* listed and active, so the next water collision update reads the freed array. That lasts a few frames in guest and up to
			* seconds in native, where the reference's 3D is released later. Every node that points at the array is cleared before it is
			* freed; the update skips a node without one (no current zones).
			*/
			struct WaterCurrentsDelete
			{
				static void* thunk(RE::ExtraWaterData* a_this, std::uint32_t a_flags)
				{
					if (const auto* currents = a_this ? a_this->currentArray : nullptr) {
						for (auto node = *g_waterNodes; node; node = *reinterpret_cast<std::uintptr_t*>(node + 0x28)) {
							auto& zones = *reinterpret_cast<const void**>(node + 0x38);
							if (zones == currents) {
								zones = nullptr;
								g_stats.waterCurrentsCleared.fetch_add(1, std::memory_order_relaxed);
							}
						}
					}
					return func(a_this, a_flags);
				}
				static inline REL::Relocation<decltype(thunk)> func;
				// BGSWaterCollisionManager's list of water phantom nodes (each node's next at +0x28).
				static inline const std::uintptr_t* g_waterNodes = nullptr;
			};

			/** @brief The round robin's case counter, from its switch (`mov eax, [rip+d]; cmp eax, 6`), or null. */
			std::int32_t* FindHousekeepingCase(std::uintptr_t a_roundRobin)
			{
				const auto* b = reinterpret_cast<const std::uint8_t*>(a_roundRobin);
				for (std::uint32_t i = 0; i + 9 <= 0x100; ++i)
					if (b[i] == 0x8B && b[i + 1] == 0x05 && b[i + 6] == 0x83 && b[i + 7] == 0xF8 && b[i + 8] == 0x06)
						return reinterpret_cast<std::int32_t*>(a_roundRobin + i + 6 + *reinterpret_cast<const std::int32_t*>(a_roundRobin + i + 2));
				return nullptr;
			}
		}
	}

	namespace detail
	{
		namespace Tail
		{
			/** @brief Plugin load, after the lane's sites were checked: the job and call-site hooks and the read patches. False leaves the lane multiplexed. */
			constexpr int kMinCpus = 8;

			bool Install(std::uintptr_t a_mainUpdate)
			{
				// The caves compare thread ids directly. Install runs on the main thread.
				g_cave.mainThread = ::GetCurrentThreadId();
				// In every mode: the engine leaves water phantoms pointing at freed current arrays (WaterCurrentsDelete).
				WaterCurrentsDelete::g_waterNodes = reinterpret_cast<const std::uintptr_t*>(REL::RelocationID(516218, 402382).address());
				{
					REL::Relocation<std::uintptr_t> waterData{ RE::VTABLE_ExtraWaterData[0] };
					WaterCurrentsDelete::func = waterData.write_vfunc(0, WaterCurrentsDelete::thunk);
				}
				::Testing::RegisterExitReport([] { logger::info("[Lane] water phantoms cleared of a freed current array: {}", g_stats.waterCurrentsCleared.load()); });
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
				const auto uiGate = InMainUpdate(0x5BA, 0xA7A, 0xA8C);
				const auto nrsLists = at(38133, 0x177, 39089, 0x18F);
				const auto nrsPostAi = at(38133, 0x1C5, 39089, 0x1DD);
				const auto housekeeping = InMainUpdate(0x44E, 0x7F6, 0x808);
				const auto entryBatchEnd = InMainUpdate(0x90, 0xAB, 0xAB);
				Check::RequireChainedCall("simulation lane", "Main::Update's UI gate", uiGate, REL::RelocationID(34551, 35406).address());
				Check::RequireChainedCall("simulation lane", "Non render-safe AI's lists", nrsLists, REL::RelocationID(40370, 41384).address());
				Check::RequireChainedCall("simulation lane", "Non render-safe AI's post AI", nrsPostAi, REL::RelocationID(35586, 36592).address());
				Check::RequireChainedCall("simulation lane", "Main::Update's housekeeping", housekeeping, REL::RelocationID(35568, 36567).address());
				Check::RequireChainedCall("simulation lane", "Main::Update's entry batch end", entryBatchEnd, REL::RelocationID(76072, 77906).address());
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
				stl::write_thunk_call<UiPumpGate>(uiGate);
				stl::write_thunk_call<NrsProcessLists>(nrsLists);
				stl::write_thunk_call<NrsPostAi>(nrsPostAi);
				// The engine's round robin, which a plugin's hook at the call site calls on to.
				g_housekeepingCase = FindHousekeepingCase(REL::RelocationID(35568, 36567).address());
				if (!g_housekeepingCase)
					logger::warn("[Lane] tail: the housekeeping round robin's case counter was not found; its FaceGen case runs beside the tail");
				stl::write_thunk_call<Housekeeping>(housekeeping);
				stl::write_thunk_call<EntryBatchEnd>(entryBatchEnd);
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
				detour(static_cast<StageReset*>(nullptr), REL::RelocationID(68163, 69510));
				if (!ok)
					RenderGraph::Fatal("simulation lane", "a job of the overlapped tail could not be detoured after its call sites were patched");
				if (g_async) {
					detour(static_cast<CellAnimations*>(nullptr), REL::RelocationID(38111, 39067));
					detour(static_cast<RagdollActor*>(nullptr), REL::RelocationID(40431, 41447));
					detour(static_cast<JobStub<kVmRenderSafe>*>(nullptr), REL::RelocationID(38117, 39073));
					detour(static_cast<JobStub<kIo>*>(nullptr), REL::RelocationID(38128, 39084));
					detour(static_cast<WaterCollisions*>(nullptr), REL::RelocationID(31305, 32089));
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
	}
}
