// Declarations shared by the simulation lane's files: Lane.cpp (state, pass rule, public API), LaneSites.cpp (Main::Update's
// call sites and the install), LaneTail.cpp (the overlapped tail), LaneTailReads.cpp (the tail's frame-delta read caves),
// LaneWindows.cpp (the plugins' read windows) and LaneDiagnostics.cpp (reports, watch and probe). Internal to src/Simulation.

#pragma once

#include "Simulation/Lane/Lane.h"
#include "Simulation/Step.h"
#include "Utils/AtomicStats.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>

namespace Simulation::Lane
{
	namespace detail
	{
		extern bool g_installed;
		using Simulation::detail::g_delta;
		using Simulation::detail::g_realDelta;

		/** @brief The current pass. Main thread, except the two atomics, which the frame jobs read. */
		struct Pass
		{
			bool active = false;     // an unpaused pass (Main::Update's clear call ran)
			bool lane = false;       // the pass runs the lane step
			float mainGame = 0.0f, mainReal = 0.0f;
			float laneGame = 0.0f, laneReal = 0.0f;
			RE::Main* main = nullptr;
			std::chrono::steady_clock::time_point begin{};
			// The window's split of the pass: main-thread CPU and the present's wait at its start, the player's part before the frame
			// jobs, and the frame-job wait's start.
			double cpuAtBegin = 0.0, waitAtBegin = 0.0, playerMs = 0.0, moveAnimMs = 0.0;
			std::chrono::steady_clock::time_point jobWaitBegin{};
		};
		extern Pass g_pass;
		extern std::atomic<bool> g_chainDecoupled;
		extern bool g_mainOnly;
		extern bool g_overlapPass;
		extern thread_local bool t_inline3D;
		extern bool g_flipOwed;
		/**
		* @brief Main thread, at a lane step's end, its jobs done and before its sync point: its controllers wrote the texture transforms' other
		* buffer. With the overlapped tail the index flips to it here, so there is one flip a step and none beside a running step, whose
		* controllers pick their buffer from the index. Without it the next pass keeps Main::Update's flip.
		*/
		void TexturesWritten();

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
		extern Window g_window;
		extern std::atomic<std::uint64_t> g_totalPasses, g_totalLane, g_totalMainOnly;
		extern std::atomic<std::uint64_t> g_skips, g_chainSkips, g_earlyStage9;

		// The engine's timer and time globals (Lane.cpp).
		extern float* g_frameAnimTime;
		extern std::uint32_t* g_complex;
		extern float* g_havokFrameDelta;

		template <class T>
		T Fn(int a_se, int a_ae)
		{
			return reinterpret_cast<T>(REL::RelocationID(a_se, a_ae).address());
		}

		std::uintptr_t At(int a_seFn, std::ptrdiff_t a_seOff, int a_aeFn, std::ptrdiff_t a_aeOff);
		std::uintptr_t InMainUpdate(std::ptrdiff_t a_se, std::ptrdiff_t a_ae, std::ptrdiff_t a_ae17);

		void LogWindow();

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
		extern DeltaWatch g_watch;
		void ArmDeltaWatch();
		std::string DeltaWatchLines();

		/** @brief CS_SIM_LIST_WATCH=1: data breakpoints on actors' timed lists (LaneListWatch.cpp). At data loaded. */
		namespace ListWatch
		{
			void Install();
		}

		// The overlapped tail (LaneTail.cpp, LaneTailReads.cpp, LaneWindows.cpp).
		namespace Tail
		{
			extern bool g_available;
			extern std::atomic<bool> g_step;
			extern std::atomic<bool> g_outstanding;
			extern std::atomic<std::uint64_t> g_joins;  // tails joined, stepped after g_outstanding clears
			extern void* g_stages;
			extern bool g_resetSkipped;
			extern float g_laneGame, g_laneReal;
			extern std::uint32_t g_entryWindow;
			extern std::atomic<bool> g_reading;

			enum Job : std::uint32_t
			{
				kGarbage,
				kRefMovement,
				kHavokReset,
				kPollControls,
				kPostProcess,
				kFaceMorphing,
				kPostReset,
				kVmRenderSafe,
				kIo,
				kJobs
			};
			extern std::array<std::atomic<std::uint64_t>, kJobs> g_skipped;

			// The read window and the writers in one word: bit 31 is the open window, bits 16-30 the open window's number, bits 0-15 the
			// writers in flight. A window's id is its open bit and number. A close names the window it ends, so a copy group that ends on a
			// worker after the main thread opened the next window does not close that one.
			constexpr std::uint32_t kOpen = 0x80000000u;
			constexpr std::uint32_t kNumberMask = 0x7FFF0000u, kNumberOne = 0x00010000u, kCountMask = 0x0000FFFFu;
			constexpr std::uint32_t kIdMask = kOpen | kNumberMask;
			extern std::atomic<std::uint32_t> g_gate;
			extern std::atomic<std::uint32_t> g_openSite;
			extern thread_local std::uint32_t t_writerDepth;
			extern thread_local bool t_counted;
			extern void (*g_afterWriter)();

			extern std::atomic<int> g_cellScope;
			extern std::uint32_t g_playerHandle;
			extern std::atomic<void (*)(void*)> g_afterRagdolls;
			extern std::atomic<void*> g_afterRagdollsArg;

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
				// Head jobs at a tick or a join and their delay after list 4's end, the step proper's writer span taken back.
				std::atomic<std::uint64_t> headsAtTick{ 0 }, headsAtJoin{ 0 }, headDelayNs{ 0 }, headDelayMaxNs{ 0 }, joinList4Waits{ 0 }, joinList4Ns{ 0 };
				std::atomic<std::uint64_t> stepPauses{ 0 }, stepResumeWaits{ 0 }, stepResumeNs{ 0 }, playerRagdolls{ 0 }, flipsAtJoin{ 0 };
				// The housekeeping round robin's FaceGen case put off to the join beside a tail.
				std::atomic<std::uint64_t> faceGenDeferred{ 0 }, faceGenAtJoin{ 0 };
				// Main::Update's entry batch end put off beside a tail, and the joins that ended the batches.
				std::atomic<std::uint64_t> batchEndsDeferred{ 0 }, batchEndsAtJoin{ 0 };
				// Constraints and actions waiting to be added that a remove flush left queued, and those removed before they were added.
				std::atomic<std::uint64_t> queuedAddsKept{ 0 }, queuedAddsCancelled{ 0 };
				// The water collision update the tail left to the join, and the joins that ran it.
				std::atomic<std::uint64_t> waterDeferred{ 0 }, waterAtJoin{ 0 };
			};
			extern Stats g_stats;
			extern std::atomic<std::uint64_t> g_releaseNs, g_lastWriterEndNs;

			bool OnMainThread();
			/** @brief Keeps the world's remove flushes from dropping queued adds (LaneBatchQueues.cpp). False if a function could not be detoured. */
			bool InstallBatchQueues();
			bool Finished();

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
			* @brief Where the main thread opens a read window: only where another plugin writes engine state the tail reads.
			*/
			enum class WindowSite : std::uint32_t
			{
				Entry,        // Main::Update's entry to its stage reset: CBPC's bone writes
				TempEffects,  // the temp effects call (AE +0x8E6, 1.7.104 +0x8F8) to the capture: HDT-SMP's bone writes at +0x9DC come before the capture
				Epilogue      // Main::Update's last call (AE +0xC37, 1.7.104 +0xC49) to its return: IED's and SDS's actor 3D writes at the epilogue (+0xC3C, +0xC4E)
			};

			std::uint32_t OpenWindow(WindowSite a_site);
			void CloseWindow(std::uint32_t a_id = 0);
			void ResumeCellWriter();

			enum Copy : std::uint32_t
			{
				kDeltaCopy,
				kAnimCopy,
				kHavokCopy,
				kStepCopy,
				kStepSizeCopy,
				kCopies
			};
			struct CaveState
			{
				std::uint32_t mainThread = 0;  // +0
				std::uint32_t laneOn = 0;      // +4
				float copies[kCopies]{};       // +8: delta, QFrameAnimTime, the Havok frame delta, the Havok step time, its step size
			};
			extern CaveState g_cave;
			extern std::uint32_t g_cavesPatched;
			void PatchReads(const void* a_delta, const void* a_anim, const void* a_havok, const void* a_step, const void* a_stepSize);

			bool SpecialPass();

			enum class JoinReason
			{
				LanePass,  // the next lane pass's start
				Done,      // a pass's start found the tail done
				Special,   // work that needs the engine to itself: a save, a load, a queued move, a pause, the game's reset or end
				Idle,      // a tick whose idle callbacks were skipped too long, or that found the tail done
				Other      // a test command, a mounted player
			};

			void Join(JoinReason a_reason);

			/**
			 * @brief Main::Update's stage event reset (its first call, SE 35565 +0x1E / AE 36564 +0x3E): kept from a tail that still waits
			 * on its events. A detour on the reset function (SE 68163 / AE 69510), whose only caller that is, so a plugin's hook on the
			 * call (.NET Script Framework's frame event rewrites it into a jump) runs around it every pass.
			 */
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

			/** @brief Main thread, in Main::Update: joins the last step's tail, then resets the stage events if this pass's start kept them for it. */
			inline void JoinAndReset(JoinReason a_reason)
			{
				Join(a_reason);
				if (g_resetSkipped && g_stages) {
					StageReset::func(g_stages);
					g_resetSkipped = false;
				}
			}

			std::string StatsLine();
			bool Install(std::uintptr_t a_mainUpdate);
		}

		namespace FootIk
		{
			std::uint8_t* PlayerFlag();
		}

		void PlayerMovementAndAnimation();
		void Player3D();
		void EnterLaneTime();
		void LeaveLaneTime();
		void BeginPass();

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
		extern HitProbe g_hitProbe;
		extern bool g_probing;
	}
}
