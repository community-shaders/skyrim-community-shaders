#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>

namespace DCLF
{
	/**
	 * @brief When a worker may touch the engine's scene graph: the game-side capture window (roadmap phase 6).
	 *
	 * It is open while the engine only reads its scene graph: from DCLF's game half (FrameDriver::GameFrameStart, at Main::Draw's
	 * SetupSunAndSky, or a dropped update's game half) to the start of the engine's next update jobs: guest's Present (CloseAtPresent),
	 * native's end of the update's renders, or a routed update's end of its game frame right before the publish, before CS raises the job
	 * stages (Close), and at the latest the end of Main::Update's call of Main::DrawFrame (Close). Before the game half, DrawFrame writes
	 * the scene graph (the decal manager's attaches). The render side never takes a lease: it reads publications and DCLF's ticket. A worker takes a
	 * Lease per item or bounded chunk, and a refused lease means the window closed, so it leaves the rest for the next window. Closing
	 * first waits for the window's frame values sampling (so no update's rows and poses are left out), then for leases in flight, so the
	 * engine writes after it never run beside a worker in engine memory. One atomic word holds the open bit, the writers' suspensions
	 * and the lease count, so no lease can be taken after a close has seen the count.
	 */
	class EngineReadWindow
	{
	public:
		/** @brief Who asks for a lease, for the report's refusals per user. */
		enum class LeaseUser : std::uint8_t
		{
			SampleItems,     // the frame values sampling job: placements and skin palettes (a chunk of items)
			SampleRoots,     // the sampling job: kept roots (a chunk)
			SampleKeys,      // the sampling job: move keys of movers and roots, Havok's moved nodes
			SampleShading,   // the sampling job: shading rows (a chunk)
			FadeBounds,      // the sampling job's fade-root-bounds pool (a chunk)
			FadeSeeds,       // the sampling job's fade-seeds pool (one item)
			CutPlans,        // the primary cull's entry plans (one entry)
			Classification,  // the coordinator's live sun and light entries (one geometry)
			FrameStart,      // the frame start's pins, category capture post and fade node answers (one item)
			LightFilter,     // the local light cull's filter build (one category node)
			CullCounters,    // the CPU cull counters' diagnostic sample (one draw input)
			Other,
			kCount
		};
		static constexpr std::size_t kLeaseUsers = static_cast<std::size_t>(LeaseUser::kCount);
		static constexpr const char* kLeaseUserNames[kLeaseUsers] = { "sample items", "sample roots", "sample keys", "sample shading", "fade bounds",
			"fade seeds", "cut plans", "classification", "frame start", "light filter", "cull counters", "other" };

		/** @brief Main thread, DCLF's game half: the engine only reads its scene graph from here, so workers may read. */
		static void Open();
		/**
		 * @brief Main thread, game side, before the next update's game logic. Finishes the window's frame values sampling (running it here
		 * when no worker has started it), then refuses new leases and returns once the leases in flight are released.
		 */
		static void Close();

		/**
		 * @brief Guest's Present: the engine's next update jobs start here. Closes as Close does, but only inside a game update (a
		 * loading screen's Present on the serving thread is outside one). Native closes at the end of the update's renders instead.
		 */
		static void CloseAtPresent();
		/** @brief Whether the window is open, suspended by a writer or not. */
		static bool IsOpen() { return (state.load(std::memory_order_acquire) & kOpen) == kOpen; }
		/**
		 * @brief An engine writer's thread, inside the window. Refuses new leases until Resume and waits for those in flight. Writers may
		 * overlap, and the window resumes at the last Resume. A Close meanwhile still closes it.
		 */
		static void Suspend();
		static void Resume();

		/** @brief One item's access to engine memory. False means the window is closed and the item must not be done. */
		class Lease
		{
		public:
			explicit Lease(LeaseUser a_user = LeaseUser::Other);
			~Lease();
			Lease(Lease&& a_other) noexcept :
				held(std::exchange(a_other.held, false)) {}
			Lease(const Lease&) = delete;
			Lease& operator=(const Lease&) = delete;
			Lease& operator=(Lease&&) = delete;
			explicit operator bool() const { return held; }

		private:
			bool held = false;
		};

		/**
		 * @brief Marks the game thread while it runs the game half's own window job (the frame values sampling it kicked): its leases are
		 * game-side, not the render side's that the main-thread count catches.
		 */
		class WindowJob
		{
		public:
			WindowJob() :
				outer(std::exchange(windowJobHere, true)) {}
			~WindowJob() { windowJobHere = outer; }
			WindowJob(const WindowJob&) = delete;
			WindowJob& operator=(const WindowJob&) = delete;

		private:
			bool outer;
		};

		/** @brief Set on threads running DCLF's scene work. */
		static inline thread_local bool sceneWork = false;
		/** @brief Marks the thread as running a job the render side kicked. A lease asked for on it is counted: the render side takes none. */
		class RenderSideJob
		{
		public:
			RenderSideJob() :
				outer(std::exchange(renderSideJob, true)) {}
			~RenderSideJob() { renderSideJob = outer; }
			RenderSideJob(const RenderSideJob&) = delete;
			RenderSideJob& operator=(const RenderSideJob&) = delete;

		private:
			bool outer;
		};
		/** @brief An access to engine memory, counted as a defect when a scene work thread holds no lease. */
		static void Touch(const char* a_site)
		{
			if (sceneWork && !heldHere)
				NoteUnleased(a_site);
		}

		/** @brief The report's counters since the last Take. */
		struct Counters
		{
			std::uint64_t closes = 0, closesWaited = 0, suspends = 0, suspendsWaited = 0, refused = 0, unleased = 0, mainThreadLeases = 0, renderSideJobLeases = 0;
			std::uint64_t windowJobLeases = 0;  // leases of the sampling job the game thread ran (HelpSampling)
			std::uint64_t ranAtClose = 0;  // sampling jobs the closing thread ran itself, none having started them
			double ranAtCloseUs = 0.0;
			std::uint64_t samplingWaits = 0;  // closes that waited for the window's sampling job
			double waitedUs = 0.0, waitedMaxUs = 0.0, suspendWaitedUs = 0.0, suspendWaitedMaxUs = 0.0, samplingWaitedUs = 0.0, samplingWaitedMaxUs = 0.0;
			const char* unleasedFirst = nullptr;
			bool any = false;  // a close or an unleased access since the last Take
			/** @brief One user's leases. An interval runs from one close to the next; a refusal after a close counts in the next. */
			struct User
			{
				std::uint64_t granted = 0, refusedClosed = 0, refusedSuspended = 0;
				std::uint64_t intervalsRefused = 0;  // intervals with a refusal
				std::uint64_t intervalsStarved = 0;  // intervals with a refusal and no lease granted
				std::uint64_t longestStarved = 0;    // the longest run of starved intervals that ended or went on in this report
			};
			std::array<User, kLeaseUsers> users{};
			/** @brief Where the window's sampling job was when its close began, and the close's wait for it. */
			struct SamplingAtClose
			{
				std::uint64_t closes = 0;
				double waitedUs = 0.0;
			};
			SamplingAtClose sampledBefore, runningAtClose, queuedAtClose;  // finished, started, not started (the close ran it)
			// The sampling job's hops, summed over the closes that had one (sampleTimed), in microseconds: kick to start, start to its
			// chain turn, the turn to its engine reads' end, and kick to the close's start. Maxes too.
			std::uint64_t sampleTimed = 0, kickToStartOver500Us = 0;
			double kickToStartUs = 0.0, startToTurnUs = 0.0, turnToSampledUs = 0.0, kickToCloseUs = 0.0;
			double kickToStartMaxUs = 0.0, startToTurnMaxUs = 0.0, turnToSampledMaxUs = 0.0;
		};
		/** @brief Any thread (the reports). Takes and resets the counters. */
		static Counters Take();

	private:
		static void NoteUnleased(const char* a_site);
		/** @brief Spins until no lease is in flight. Returns the microseconds it waited. */
		static double DrainLeases();

		// The open bit, the count of writers suspending it, and the leases in flight below. A lease is taken only while open and not
		// suspended.
		static constexpr std::uint32_t kOpen = 1u << 31;
		static constexpr std::uint32_t kSuspendUnit = 1u << 24;
		static constexpr std::uint32_t kSuspended = kOpen - kSuspendUnit;
		static constexpr std::uint32_t kLeases = kSuspendUnit - 1;
		/** @brief Counts a close and its wait. */
		static void NoteClose(std::uint32_t a_before);
		/** @brief Close's first step: returns once the frame values sampling kicked in this window has read the engine. */
		static void WaitWindowSampling();
		static inline thread_local std::uint32_t heldHere = 0;  // the leases this thread holds
		static inline std::atomic<std::uint64_t> unleased{ 0 };
		static inline std::atomic<const char*> unleasedFirst{ nullptr };
		static inline std::atomic<std::uint32_t> state{ 0 };
		static inline std::atomic<std::uint64_t> refused{ 0 };
		// Per lease user: the leases, and the interval's refusals and grants, which the close turns into interval counts.
		struct UserState
		{
			std::atomic<std::uint64_t> granted{ 0 }, refusedClosed{ 0 }, refusedSuspended{ 0 };
			std::atomic<std::uint32_t> refusedSince{ 0 }, grantedSince{ 0 };
			std::atomic<std::uint64_t> intervalsRefused{ 0 }, intervalsStarved{ 0 }, longestStarved{ 0 };
			std::uint64_t starvedRun = 0;  // the closing thread's
		};
		static inline std::array<UserState, kLeaseUsers> users{};
		/** @brief The closing thread, at a close: ends the interval for each user. */
		static void EndUserIntervals();
		// The sampling job at the closes, and its hops. The closing thread adds, the reports take. Microseconds.
		struct SamplingState
		{
			std::atomic<std::uint64_t> sampledBefore{ 0 }, runningAtClose{ 0 }, queuedAtClose{ 0 };
			std::atomic<std::uint64_t> sampledBeforeNs{ 0 }, runningAtCloseNs{ 0 }, queuedAtCloseNs{ 0 };
			std::atomic<std::uint64_t> timed{ 0 }, kickToStartOver500{ 0 }, kickToStartNs{ 0 }, startToTurnNs{ 0 }, turnToSampledNs{ 0 }, kickToCloseNs{ 0 };
			std::atomic<std::uint64_t> kickToStartMaxNs{ 0 }, startToTurnMaxNs{ 0 }, turnToSampledMaxNs{ 0 };
			std::uint64_t timedSeq = 0;  // the closing thread's: the newest job counted
		};
		static inline SamplingState sampling{};
		// Leases taken on the main thread, which is the render side inside the window. Any is a defect: the render side reads publications.
		static inline std::atomic<std::uint64_t> mainThreadLeases{ 0 };
		// Leases asked for on a thread inside a RenderSideJob. Any is a defect.
		static inline thread_local bool renderSideJob = false;
		static inline std::atomic<std::uint64_t> renderSideJobLeases{ 0 };
		static inline thread_local bool windowJobHere = false;
		static inline std::atomic<std::uint64_t> windowJobLeases{ 0 };
		static inline std::atomic<std::uint64_t> ranAtClose{ 0 }, ranAtCloseNs{ 0 };
		/** @brief Close: runs the window's sampling job on this thread when no runner has started it. True when it did. */
		static bool RunSamplingHere();
		// The closing thread adds, the reports take. Waits in nanoseconds.
		static inline std::atomic<std::uint64_t> closes{ 0 }, closesWaited{ 0 }, waitedNs{ 0 }, waitedMaxNs{ 0 };
		static inline std::atomic<std::uint64_t> samplingWaits{ 0 }, samplingWaitedNs{ 0 }, samplingWaitedMaxNs{ 0 };
		// The writer's thread. Waits are in whole microseconds.
		static inline std::atomic<std::uint64_t> suspends{ 0 }, suspendsWaited{ 0 }, suspendWaitedUs{ 0 }, suspendWaitedMaxUs{ 0 };
	};
}

// The release guard is a diagnostic, included here until its callers include it.
#include "Features/DrawcallLimitFix/Diagnostics/Engine/ReleaseGuard.h"
