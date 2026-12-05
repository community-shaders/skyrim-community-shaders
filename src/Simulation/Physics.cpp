// The Havok world split, stages S0 (observe), S1 (queue) and S2 (async): its state, the input set, the world word that orders
// the tail's step against the main thread, and the public API. See Physics.h, docs/development/plans/havok-design.md and
// havokasync.md. The hooks are in PhysicsHooks.cpp, the probes and reports in PhysicsProbes.cpp.

#include "Simulation/Physics.h"
#include "Simulation/PhysicsInternal.h"

#include "RenderGraph/FrameAnchors.h"
#include "Simulation/Lane.h"
#include "Simulation/PhysicsCost.h"
#include "Utils/AtomicStats.h"
#include "Utils/Runtime.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace Simulation::Physics
{
	using namespace detail;

	namespace detail
	{
		bool g_installed = false;
		bool g_probes = false;                 // CS_HAVOK_PROBES=1
		bool g_queue = false;                  // the input set: the hooks are in
		bool g_asyncSwitch = false;            // the step may run in the tail: the hooks are in
		std::atomic<bool> g_asyncOn{ false };  // and no unchecked Havok plugin is loaded (kDataLoaded)

		// The Havok step's time globals: bhkWorld::SetFrameDelta's frame delta (the time the next step advances) and step size.
		float* g_frameDelta = nullptr;  // SE 512261 / AE 389089
		float* g_stepSize = nullptr;    // SE 512263 / AE 389091

		thread_local bool t_inStep = false;            // this thread runs the step (its outermost call)
		thread_local std::uint32_t t_lockDepth = 0;    // world lock uses held by this thread (probes only)

		std::atomic<DWORD> g_stepThread{ 0 };          // the thread running a step, or 0
		bool g_mainTick = false;                        // main thread: after the frame-job wait

		/** @brief A step runs on another thread. */
		bool Beside() noexcept
		{
			const auto stepping = g_stepThread.load(std::memory_order_acquire);
			return stepping != 0 && stepping != ::GetCurrentThreadId();
		}

		// ---- the segment ----

		Stats g_stats;

		std::atomic<bool> g_counting{ true };
		std::string g_segment = "start";
		bool g_segmentTimed = false;
		bool g_segmentDumped = false;
		std::chrono::steady_clock::time_point g_segmentStart = std::chrono::steady_clock::now();
		double g_segmentSeconds = 0.0;

		bool Counting() noexcept { return g_counting.load(std::memory_order_relaxed); }

		// ---- the input set (S1) ----

		std::mutex g_setLock;
		std::vector<Entry> g_set;
		std::unordered_map<RE::bhkRigidBody*, std::uint32_t> g_setIndex;

		StepTime g_time;
		std::atomic<float> g_laneFrameDelta{ 0.0f };

		RE::hkpWorld* WorldOf(RE::bhkRigidBody* a_body)
		{
			auto* hk = a_body ? static_cast<RE::hkpWorldObject*>(a_body->referencedObject.get()) : nullptr;
			return hk ? hk->world : nullptr;
		}

		/** @brief The step time the call would read now: an overlapped tail reads the lane step's copy (Lane's caves), others the global. */
		float StepTimeNow()
		{
			if (!::FrameAnchors::IsMainThread() && Lane::TailOutstanding())
				return g_laneFrameDelta.load(std::memory_order_relaxed);
			return *g_frameDelta;
		}

		bool Record(RE::bhkRigidBody* a_body, const float* a_position, const float* a_rotation)
		{
			if (!WorldOf(a_body)) {
				if (Counting())
					g_stats.direct.fetch_add(1, std::memory_order_relaxed);
				return false;
			}
			Entry entry{ .body = a_body, .stepTime = StepTimeNow() };
			std::copy_n(a_position, 3, entry.position);
			std::copy_n(a_rotation, 4, entry.rotation);
			std::scoped_lock lock(g_setLock);
			if (const auto it = g_setIndex.find(a_body); it != g_setIndex.end()) {
				// The last drive wins: a drive sets velocities from the body's current place, which only a step moves.
				auto& kept = g_set[it->second];
				std::copy_n(entry.position, 4, kept.position);
				std::copy_n(entry.rotation, 4, kept.rotation);
				kept.stepTime = entry.stepTime;
				if (Counting())
					g_stats.replaced.fetch_add(1, std::memory_order_relaxed);
				return true;
			}
			a_body->IncRefCount();
			g_setIndex.emplace(a_body, static_cast<std::uint32_t>(g_set.size()));
			g_set.push_back(entry);
			if (Counting())
				g_stats.queued.fetch_add(1, std::memory_order_relaxed);
			return true;
		}

		/** @brief The step's time inputs from the lane step's set. The stepping thread, before the step; nothing else runs then (S1). */
		void RestoreStepTime()
		{
			if (!g_time.valid.exchange(false, std::memory_order_acq_rel))
				return;
			if (Counting())
				g_stats.timeKept.fetch_add(1, std::memory_order_relaxed);
			if (*g_frameDelta != g_time.frameDelta || *g_stepSize != g_time.stepSize) {
				if (Counting())
					g_stats.timeRestored.fetch_add(1, std::memory_order_relaxed);
				*g_frameDelta = g_time.frameDelta;
				*g_stepSize = g_time.stepSize;
			}
		}
	}

	namespace
	{
		void ResetStats()
		{
			auto& s = g_stats;
			for (auto* a : { &s.steps, &s.stepNs, &s.stepMaxNs, &s.warm, &s.warmNs, &s.psi, &s.cellJobs, &s.cellNs, &s.ragdollJobs, &s.ragdollNs, &s.tailBesideSteps, &s.passes, &s.mainOnly,
					 &s.firstAfterStep, &s.firstWithLock, &s.gapNs, &s.waits, &s.waitNs, &s.waitMaxNs, &s.queued, &s.replaced, &s.direct, &s.applied, &s.dropped, &s.setMax, &s.applyNs,
					 &s.timeKept, &s.timeRestored, &s.driveTimeDiffers, &s.settersBeside, &s.drainEntries, &s.laneUs, &s.advanceUs, &s.capRaised, &s.tailSteps,
					 &s.gateWaits, &s.gateNs, &s.gateMaxNs, &s.gateAtJoin, &s.gateIdle, &s.fronts, &s.frontWaits, &s.frontWaitNs, &s.frontWaitMaxNs, &s.ticks, &s.tickWaits, &s.stepStartWaits, &s.stepStartNs, &s.stepStartMaxNs,
					 &s.tickWaitNs, &s.tickWaitMaxNs, &s.quietMisses, &s.mainLocksBeside, &s.mainLockBesideNs })
				a->store(0, std::memory_order_relaxed);
			for (auto& h : s.waitHist)
				h.store(0, std::memory_order_relaxed);
			g_sites.Reset();
			g_watchHits.Reset();
		}

		// ---- S2: the tail's step and the main thread (async) ----
		//
		// One word holds who uses the world: the main thread's player phase (kWorldFront), its main tick (kWorldTick, Player3D and the
		// equip queue) or a short read (kWorldQuiet), a plugin's main-thread world work (kWorldPlugin), a join that waits for the tail
		// (kWorldJoining), and the tail's step proper with its input set (kWorldStep). The Cell animations job holds the step until a player
		// phase has ended after the lane pass released it (by default), or the main thread idles 0.5 ms after its tick or sleeps in the
		// update-rate cap (kWorldIdle), or a join waits: the step then runs beside the middle of a main pass (cull, capture, game frame),
		// where the main thread does not use the world. The step proper itself waits while a player phase, tick, read or plugin's work
		// runs, unless a join waits; a player phase, tick or plugin's work that finds it running waits for its end.
		constexpr std::uint32_t kWorldFront = 1, kWorldQuiet = 2, kWorldStep = 4, kWorldJoining = 8, kWorldTick = 16, kWorldIdle = 32, kWorldPlugin = 64;
		std::atomic<std::uint32_t> g_world{ 0 };
		std::atomic<std::uint64_t> g_frontEnds{ 0 };
		// The main tick's end, counted and timed: a main thread that starts no player phase soon after it (a capped rate waits there,
		// or the next pass is a lane pass, which joins first) lets the step start.
		std::atomic<std::uint64_t> g_tickEnds{ 0 }, g_tickEndNs{ 0 };
		constexpr std::uint64_t kIdleAfterTickNs = 500'000;

		void WakeWorld() noexcept
		{
			::WakeByAddressAll(&g_world);
		}

		/** @brief Waits while a_mask is set in the word; true if it waited. a_ns gets the time. Every clear of a bit wakes the word. */
		bool WaitWhile(std::uint32_t a_mask, std::uint64_t& a_ns) noexcept
		{
			auto s = g_world.load(std::memory_order_acquire);
			if (!(s & a_mask))
				return false;
			const auto start = Util::SteadyNowNs();
			while (s & a_mask) {
				::WaitOnAddress(&g_world, &s, sizeof(s), INFINITE);
				s = g_world.load(std::memory_order_acquire);
			}
			a_ns = Util::SteadyNowNs() - start;
			return true;
		}

		/** @brief Main thread: sets a_bit once the step proper is not running; true if it waited (a_ns). */
		bool AcquireMain(std::uint32_t a_bit, std::uint64_t& a_ns) noexcept
		{
			bool waited = false;
			for (auto s = g_world.load(std::memory_order_acquire);;) {
				if (s & kWorldStep) {
					std::uint64_t ns = 0;
					waited = WaitWhile(kWorldStep, ns) || waited;
					a_ns += ns;
					s = g_world.load(std::memory_order_acquire);
					continue;
				}
				if (g_world.compare_exchange_weak(s, s | a_bit, std::memory_order_acq_rel, std::memory_order_acquire))
					return waited;
			}
		}
	}

	namespace detail
	{
		/** @brief The tail's stepping thread: the step proper starts once no player phase, tick or read runs, or a join waits. */
		void AcquireStep() noexcept
		{
			std::uint64_t start = 0;
			for (auto s = g_world.load(std::memory_order_acquire);;) {
				if ((s & (kWorldFront | kWorldTick | kWorldQuiet | kWorldPlugin)) && !(s & kWorldJoining)) {
					if (!start)
						start = Util::SteadyNowNs();
					// FrontEnd, AtTickEnd, QuietEnd and PluginEnd clear their bits, and JoinBegin sets the join's, each with a wake.
					::WaitOnAddress(&g_world, &s, sizeof(s), INFINITE);
					s = g_world.load(std::memory_order_acquire);
					continue;
				}
				if (g_world.compare_exchange_weak(s, s | kWorldStep, std::memory_order_acq_rel, std::memory_order_acquire))
					break;
			}
			if (start && Counting()) {
				const auto ns = Util::SteadyNowNs() - start;
				g_stats.stepStartWaits.fetch_add(1, std::memory_order_relaxed);
				g_stats.stepStartNs.fetch_add(ns, std::memory_order_relaxed);
				Util::AtomicMax(g_stats.stepStartMaxNs, ns);
			}
		}

		/** @brief The step's hold ends: the main thread's player phase and tick may go on. */
		void EndStepHold() noexcept
		{
			if (g_world.fetch_and(~kWorldStep, std::memory_order_acq_rel) & kWorldStep)
				WakeWorld();
		}

		/** @brief After the frame-job wait, before the lane's sync point (main thread). */
		void AtTickFront()
		{
			g_mainTick = true;
			// Async: the tick's Player3D reads the player's controller and bodies, and its equip queue adds bodies: not beside the step.
			if (g_asyncOn.load(std::memory_order_relaxed)) {
				std::uint64_t ns = 0;
				const bool waited = AcquireMain(kWorldTick, ns);
				if (Counting()) {
					g_stats.ticks.fetch_add(1, std::memory_order_relaxed);
					if (waited) {
						g_stats.tickWaits.fetch_add(1, std::memory_order_relaxed);
						g_stats.tickWaitNs.fetch_add(ns, std::memory_order_relaxed);
						Util::AtomicMax(g_stats.tickWaitMaxNs, ns);
					}
				}
			}
			if (!Counting())
				return;
			g_stats.passes.fetch_add(1, std::memory_order_relaxed);
			if (Lane::MainOnlyPass())
				g_stats.mainOnly.fetch_add(1, std::memory_order_relaxed);
		}

		/** @brief After the frame-job wait, after the lane's and CS's callbacks (main thread): the next pass's front begins. */
		void AtTickEnd()
		{
			g_mainTick = false;
			if (g_asyncOn.load(std::memory_order_relaxed)) {
				if (g_world.fetch_and(~kWorldTick, std::memory_order_acq_rel) & kWorldTick)
					WakeWorld();
				g_tickEndNs.store(Util::SteadyNowNs(), std::memory_order_relaxed);
				g_tickEnds.fetch_add(1, std::memory_order_release);
			}
			MaybeArmWatch();
			if (g_segmentTimed && Counting()) {
				g_segmentSeconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - g_segmentStart).count();
				if (g_segmentSeconds >= kSegmentSeconds)
					g_counting.store(false, std::memory_order_relaxed);
			}
		}

		/** @brief Main thread, right after a lane pass's frame-job wait: list 4 (the step and its consumers) is done. */
		void AtLaneRelease()
		{
			if (Lane::MainOnlyPass())
				return;
			g_releaseNs = Util::SteadyNowNs();
			g_firstPending = true;
			if (Counting())
				g_stats.firstAfterStep.fetch_add(1, std::memory_order_relaxed);
		}
	}

	bool StepRunning() noexcept
	{
		return g_installed && Beside();
	}

	bool WaitStepEnd() noexcept
	{
		if (!g_installed)
			return false;
		bool waited = false;
		for (auto stepping = g_stepThread.load(std::memory_order_acquire); stepping != 0 && stepping != ::GetCurrentThreadId();
			 stepping = g_stepThread.load(std::memory_order_acquire)) {
			::WaitOnAddress(&g_stepThread, &stepping, sizeof(stepping), INFINITE);
			waited = true;
		}
		return waited;
	}

	bool InSegment() noexcept
	{
		return g_counting.load(std::memory_order_relaxed);
	}

	bool QueueOn() noexcept
	{
		return g_queue;
	}

	bool AsyncOn() noexcept
	{
		return g_asyncOn.load(std::memory_order_relaxed);
	}

	void FrontBegin() noexcept
	{
		if (!g_asyncOn.load(std::memory_order_relaxed))
			return;
		std::uint64_t waitedNs = 0;
		const bool waited = AcquireMain(kWorldFront, waitedNs);
		if (!Counting())
			return;
		g_stats.fronts.fetch_add(1, std::memory_order_relaxed);
		if (waited) {
			g_stats.frontWaits.fetch_add(1, std::memory_order_relaxed);
			g_stats.frontWaitNs.fetch_add(waitedNs, std::memory_order_relaxed);
			Util::AtomicMax(g_stats.frontWaitMaxNs, waitedNs);
		}
	}

	void FrontEnd() noexcept
	{
		if (!g_asyncOn.load(std::memory_order_relaxed))
			return;
		g_frontEnds.fetch_add(1, std::memory_order_acq_rel);
		g_world.fetch_and(~kWorldFront, std::memory_order_acq_rel);
		WakeWorld();
	}

	void JoinBegin() noexcept
	{
		if (!g_asyncSwitch)
			return;
		g_world.fetch_or(kWorldJoining, std::memory_order_acq_rel);
		WakeWorld();
	}

	void JoinEnd() noexcept
	{
		if (g_asyncSwitch)
			g_world.fetch_and(~kWorldJoining, std::memory_order_acq_rel);
	}

	void StepWindowOpen() noexcept
	{
		const auto ends = g_frontEnds.load(std::memory_order_acquire);
		const auto ticks = g_tickEnds.load(std::memory_order_acquire);
		const auto start = Util::SteadyNowNs();
		bool waited = false, joined = false, idled = false;
		for (auto s = g_world.load(std::memory_order_acquire);;) {
			// Idle: the main thread sleeps in the update-rate cap, or a tick ended after the release and no player phase began for a while.
			const bool ticked = g_tickEnds.load(std::memory_order_acquire) != ticks;
			const std::uint64_t sinceTick = ticked ? Util::SteadyNowNs() - g_tickEndNs.load(std::memory_order_relaxed) : 0;
			const bool idle = (s & kWorldIdle) || (ticked && sinceTick > kIdleAfterTickNs);
			const bool due = (s & kWorldJoining) || g_frontEnds.load(std::memory_order_acquire) != ends || idle;
			if (due && !(s & kWorldFront)) {
				joined = (s & kWorldJoining) != 0;
				idled = idle && !joined && g_frontEnds.load(std::memory_order_relaxed) == ends;
				break;
			}
			waited = true;
			// A pass with no player phase joins (loads, saves, pauses and moves are special passes, Lane::Join) or idles, and each wakes
			// the word. After a tick's end the wait lasts until kIdleAfterTickNs has passed, rounded up to whole milliseconds.
			DWORD timeout = INFINITE;
			if (ticked && !idle)
				timeout = static_cast<DWORD>((kIdleAfterTickNs - sinceTick + 999'999) / 1'000'000);
			::WaitOnAddress(&g_world, &s, sizeof(s), timeout);
			s = g_world.load(std::memory_order_acquire);
		}
		if (!Counting() || !waited)
			return;
		const auto ns = Util::SteadyNowNs() - start;
		g_stats.gateWaits.fetch_add(1, std::memory_order_relaxed);
		g_stats.gateNs.fetch_add(ns, std::memory_order_relaxed);
		Util::AtomicMax(g_stats.gateMaxNs, ns);
		if (joined)
			g_stats.gateAtJoin.fetch_add(1, std::memory_order_relaxed);
		if (idled)
			g_stats.gateIdle.fetch_add(1, std::memory_order_relaxed);
	}

	void StepWindowClose() noexcept
	{
		EndStepHold();
	}


	bool QuietBegin() noexcept
	{
		if (!g_asyncOn.load(std::memory_order_relaxed))
			return true;
		for (auto s = g_world.load(std::memory_order_acquire);;) {
			if (s & kWorldStep) {
				if (Counting())
					g_stats.quietMisses.fetch_add(1, std::memory_order_relaxed);
				return false;
			}
			if (g_world.compare_exchange_weak(s, s | kWorldQuiet, std::memory_order_acq_rel, std::memory_order_acquire))
				return true;
		}
	}

	void IdleBegin() noexcept
	{
		if (!g_asyncOn.load(std::memory_order_relaxed))
			return;
		g_world.fetch_or(kWorldIdle, std::memory_order_acq_rel);
		WakeWorld();
	}

	void IdleEnd() noexcept
	{
		if (g_asyncOn.load(std::memory_order_relaxed))
			g_world.fetch_and(~kWorldIdle, std::memory_order_acq_rel);
	}

	bool PluginBegin(std::uint64_t& a_waitedNs) noexcept
	{
		if (!g_asyncOn.load(std::memory_order_relaxed))
			return false;
		AcquireMain(kWorldPlugin, a_waitedNs);
		return true;
	}

	void PluginEnd() noexcept
	{
		if (g_world.fetch_and(~kWorldPlugin, std::memory_order_acq_rel) & kWorldPlugin)
			WakeWorld();
	}

	void QuietEnd() noexcept
	{
		if (!g_asyncOn.load(std::memory_order_relaxed))
			return;
		g_world.fetch_and(~kWorldQuiet, std::memory_order_acq_rel);
		WakeWorld();
	}

	namespace
	{
		/**
		 * @brief Gives a decoupled lane step its whole time in the Havok step.
		 *
		 * Why it exists: Havok splits each step into at most uMaxNumPhysicsStepsPerUpdate psi steps, each no longer than the step
		 * size. SSE Display Tweaks sets that size (fMaxTime) from the main passes' frame time. A decoupled lane step covers several
		 * main passes, so its time is longer than the cap allows: Havok drops the rest into the carry, and the main-only passes'
		 * own SetFrameDelta calls spend it. Physics then ran 20-25% slow (10 s of lane time advanced the world 7.5-8 s; havokq.md).
		 * The lane step takes its whole time in the same number of psi steps, as the engine would at the lane's rate, with each
		 * psi step at most 1/30 s.
		 */
		void KeepLaneStepTime() noexcept
		{
			if (!Util::Runtime::In(Util::Runtime::kAll))
				return;
			static auto* const frameDelta = reinterpret_cast<float*>(REL::RelocationID(512261, 389089).address());
			static auto* const stepSize = reinterpret_cast<float*>(REL::RelocationID(512263, 389091).address());
			static auto* const carry = reinterpret_cast<float*>(REL::RelocationID(525047, 411517).address());
			static const auto* const maxSteps = reinterpret_cast<const std::uint32_t*>(REL::RelocationID(512291, 389139).address());
			if (*carry <= 1e-6f || *maxSteps == 0)
				return;
			const float want = *frameDelta + *carry;
			const float size = want / static_cast<float>(*maxSteps);
			if (size > 1.0f / 30.0f)
				return;
			*stepSize = (std::max)(*stepSize, size);
			*frameDelta = want;
			*carry = 0.0f;
			if (g_installed && Counting())
				g_stats.capRaised.fetch_add(1, std::memory_order_relaxed);
		}
	}

	void OnLaneStepTime() noexcept
	{
		if (g_installed && g_frameDelta && Counting())
			g_stats.laneUs.fetch_add(static_cast<std::uint64_t>(g_frameDelta[1] * 1e6f), std::memory_order_relaxed);
		KeepLaneStepTime();
		if (!g_installed || !g_frameDelta)
			return;
		g_laneFrameDelta.store(*g_frameDelta, std::memory_order_relaxed);
		if (!g_queue)
			return;
		g_time.frameDelta = *g_frameDelta;
		g_time.stepSize = *g_stepSize;
		g_time.valid.store(true, std::memory_order_release);
	}

	void Mark(std::string_view a_label)
	{
		if (!g_installed)
			return;
		if (!g_segmentDumped || Counting())
			Dump("at a mark");
		ResetStats();
		PhysicsCost::Reset();
		g_segment = a_label;
		g_segmentStart = std::chrono::steady_clock::now();
		g_segmentSeconds = 0.0;
		g_segmentTimed = true;
		g_segmentDumped = false;
		g_counting.store(true, std::memory_order_relaxed);
	}
}
