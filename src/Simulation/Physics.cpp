// The Havok world split, stages S0 (observe), S1 (queue) and S2 (async). See Physics.h, docs/development/plans/havok-design.md and
// havokasync.md.

#include "Simulation/Physics.h"

#include "Compat/Compat.h"
#include "Compat/Precision.h"

#include "RenderGraph/Engine/MainTick.h"
#include "RenderGraph/Switches.h"
#include "Scheduling/EngineJobs.h"
#include "Simulation/Lane.h"
#include "Simulation/PhysicsCost.h"
#include "Testing/Testing.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <intrin.h>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include <TlHelp32.h>

namespace Simulation::Physics
{
	namespace
	{
		std::uint64_t NowNs()
		{
			return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
		}

		void AddMax(std::atomic<std::uint64_t>& a_max, std::uint64_t a_value)
		{
			for (auto most = a_max.load(std::memory_order_relaxed); a_value > most && !a_max.compare_exchange_weak(most, a_value);) {}
		}

		Split ReadSplit()
		{
			// Unset is async, the default. Async still acts as queue on
			// fewer than 8 CPUs or while a mod on Compat::HavokAsyncBlock() is loaded.
			const auto value = Switches::Value("CS_HAVOK_SPLIT");
			if (value.empty() || value == "async")
				return Split::Async;
			if (value == "off")
				return Split::Off;
			if (value == "observe")
				return Split::Observe;
			if (value == "queue")
				return Split::Queue;
			logger::warn("[Physics] CS_HAVOK_SPLIT={} is not off, observe, queue or async; off", value);
			return Split::Off;
		}

		bool g_installed = false;
		bool g_probes = false;  // S0's probes: observe, or queue with CS_HAVOK_PROBES=1
		bool g_queue = false;
		bool g_asyncSwitch = false;            // CS_HAVOK_SPLIT=async and its hooks are in
		std::atomic<bool> g_asyncOn{ false };  // and no unchecked Havok plugin is loaded (kDataLoaded)
		DWORD g_mainThread = 0;

		// The Havok step's time globals: bhkWorld::SetFrameDelta's frame delta (the time the next step advances) and step size.
		float* g_frameDelta = nullptr;  // SE 512261 / AE 389089
		float* g_stepSize = nullptr;    // SE 512263 / AE 389091
		float* g_carry = nullptr;       // the time over the cap, carried: SE 525047 / AE 411517
		const std::uint32_t* g_maxSteps = nullptr;  // uMaxNumPhysicsStepsPerUpdate:HAVOK's value: SE 512291 / AE 389139

		thread_local std::uint32_t t_stepDepth = 0;
		thread_local bool t_inStep = false;            // this thread runs the step (its outermost call)
		thread_local std::uint32_t t_lockDepth = 0;    // world lock uses held by this thread (probes only)
		thread_local std::uintptr_t t_helperCaller = 0;  // the caller of the world's lock helper this thread is in
		thread_local std::uint32_t t_driveDepth = 0;   // inside a keyframed drive (SE 76268 / AE 78100)
		// The world lock's outermost read and write holds on this thread (probes only): when and by whom they were taken.
		thread_local std::uint32_t t_holdDepth[2]{};
		thread_local std::uint64_t t_holdStart[2]{};
		thread_local std::uintptr_t t_holdCaller[2]{};

		std::atomic<std::uintptr_t> g_worldLock{ 0 };  // the stepped world's lock (bhkWorld + 0xC598)
		std::atomic<DWORD> g_stepThread{ 0 };          // the thread running a step, or 0
		bool g_mainTick = false;                        // main thread: after the frame-job wait

		// ---- thread classes and the site table ----

		enum Class : std::uint32_t
		{
			kStep,
			kMainFront,
			kMainTick,
			kJob,
			kTail,
			kOther,
			kClasses
		};
		constexpr const char* kClassNames[kClasses] = { "step", "main front", "main tick", "lane job", "tail", "other" };

		// The threads seen in the "other" class, by id and name, for the report.
		std::mutex g_otherLock;
		std::unordered_map<DWORD, std::string> g_others;
		thread_local bool t_otherNoted = false;
		// CS's host and task workers run engine jobs outside EngineJobs' own job scope (oneTBB steals them): they count as lane jobs.
		thread_local bool t_csWorker = false;

		void NoteOther() noexcept
		{
			t_otherNoted = true;
			std::string name = "?";
			PWSTR description = nullptr;
			if (SUCCEEDED(::GetThreadDescription(::GetCurrentThread(), &description)) && description) {
				const int size = ::WideCharToMultiByte(CP_UTF8, 0, description, -1, nullptr, 0, nullptr, nullptr);
				if (size > 1) {
					name.assign(static_cast<std::size_t>(size - 1), ' ');
					::WideCharToMultiByte(CP_UTF8, 0, description, -1, name.data(), size, nullptr, nullptr);
				}
				::LocalFree(description);
			}
			if (name.starts_with("CS host worker") || name.starts_with("CS task worker")) {
				t_csWorker = true;
				return;
			}
			std::scoped_lock lock(g_otherLock);
			g_others.emplace(::GetCurrentThreadId(), std::move(name));
		}

		Class ThreadClass() noexcept
		{
			if (t_inStep)
				return kStep;
			if (::GetCurrentThreadId() == g_mainThread)
				return g_mainTick ? kMainTick : kMainFront;
			if (!t_otherNoted)
				NoteOther();
			if (t_csWorker || Scheduling::EngineJobs::InJob())
				return Lane::TailOutstanding() ? kTail : kJob;
			return kOther;
		}

		/** @brief A step runs on another thread. */
		bool Beside() noexcept
		{
			const auto stepping = g_stepThread.load(std::memory_order_acquire);
			return stepping != 0 && stepping != ::GetCurrentThreadId();
		}

		enum Kind : std::uint32_t
		{
			kRead,
			kWrite,
			kDrive,
			kLinearVelocity,
			kAngularVelocity,
			kPositionRotation,
			kContact,
			kTelekinesis,
			kWaterPlayer,
			kWaterNpc,
			kDamageDrain,
			kFirstLock,
			kReadHold,
			kWriteHold,
			kKinds
		};
		constexpr const char* kKindNames[kKinds] = { "lock read", "lock write", "keyframed drive", "SetLinearVelocity", "SetAngularVelocity", "SetPositionAndRotation",
			"FOCollisionListener contact", "telekinesis contact", "water (player)", "water (NPC)", "collision damage drain",
			"first main-thread lock after a lane release", "lock read held", "lock write held" };

		/** @brief A caller, a kind, a flag and a thread class. */
		constexpr std::uint64_t Key(std::uintptr_t a_caller, std::uint32_t a_kind, bool a_flag, Class a_class)
		{
			return (static_cast<std::uint64_t>(a_caller) << 12) | (a_kind << 4) | (a_flag ? 8u : 0u) | a_class;
		}

		/** @brief Counters by key, without locks. Keys stay; Reset zeroes the counts. */
		struct Table
		{
			static constexpr std::size_t kBits = 13;
			static constexpr std::size_t kSize = std::size_t{ 1 } << kBits;
			struct Slot
			{
				std::atomic<std::uint64_t> key{ 0 }, count{ 0 }, ns{ 0 };
			};
			std::array<Slot, kSize> slots;
			std::atomic<std::uint64_t> lost{ 0 };

			void Add(std::uint64_t a_key, std::uint64_t a_ns) noexcept
			{
				const auto h = (a_key * 0x9E3779B97F4A7C15ull) >> (64 - kBits);
				for (std::size_t i = 0; i < 64; ++i) {
					auto& slot = slots[(h + i) & (kSize - 1)];
					auto key = slot.key.load(std::memory_order_acquire);
					if (key == 0 && (slot.key.compare_exchange_strong(key, a_key, std::memory_order_acq_rel) || key == a_key))
						key = a_key;
					if (key == a_key) {
						slot.count.fetch_add(1, std::memory_order_relaxed);
						slot.ns.fetch_add(a_ns, std::memory_order_relaxed);
						return;
					}
				}
				lost.fetch_add(1, std::memory_order_relaxed);
			}

			void Reset() noexcept
			{
				for (auto& slot : slots) {
					slot.count.store(0, std::memory_order_relaxed);
					slot.ns.store(0, std::memory_order_relaxed);
				}
				lost.store(0, std::memory_order_relaxed);
			}
		};
		Table g_sites;
		Table g_watchHits;
		// Probes: the stacks of the main thread's world locks taken beside a step (few), by their frames.
		std::mutex g_besideLock;
		std::unordered_map<std::uint64_t, std::pair<std::array<void*, 8>, std::uint64_t>> g_besideStacks;

		// ---- the segment ----

		struct Stats
		{
			std::atomic<std::uint64_t> steps{ 0 }, stepNs{ 0 }, stepMaxNs{ 0 }, warm{ 0 }, warmNs{ 0 }, psi{ 0 };
			std::atomic<std::uint64_t> cellJobs{ 0 }, cellNs{ 0 }, ragdollJobs{ 0 }, ragdollNs{ 0 };
			std::atomic<std::uint64_t> tailBesideSteps{ 0 };
			// Main-only passes' fronts against a split step (S2's predicted waits).
			std::atomic<std::uint64_t> passes{ 0 }, mainOnly{ 0 }, firstAfterStep{ 0 }, firstWithLock{ 0 }, gapNs{ 0 };
			std::atomic<std::uint64_t> waits{ 0 }, waitNs{ 0 }, waitMaxNs{ 0 };
			std::array<std::atomic<std::uint64_t>, 6> waitHist{};  // 0, <0.1, <0.5, <1, <2, >=2 ms
			// The input set.
			std::atomic<std::uint64_t> queued{ 0 }, replaced{ 0 }, direct{ 0 }, applied{ 0 }, dropped{ 0 }, setMax{ 0 }, applyNs{ 0 };
			std::atomic<std::uint64_t> timeKept{ 0 }, timeRestored{ 0 }, driveTimeDiffers{ 0 }, settersBeside{ 0 };
			std::atomic<std::uint64_t> drainEntries{ 0 };
			// Lane steps' game time against what the steps advanced (decoupled), in microseconds, and the lane steps whose cap was raised.
			std::atomic<std::uint64_t> laneUs{ 0 }, advanceUs{ 0 }, capRaised{ 0 };
			// S2: steps in the tail, their start's wait for a player phase to end, and the main thread's waits for them.
			std::atomic<std::uint64_t> tailSteps{ 0 }, gateWaits{ 0 }, gateNs{ 0 }, gateMaxNs{ 0 }, gateTimeouts{ 0 }, gateAtJoin{ 0 }, gateIdle{ 0 };
			std::atomic<std::uint64_t> fronts{ 0 }, frontWaits{ 0 }, frontWaitNs{ 0 }, frontWaitMaxNs{ 0 };
			std::atomic<std::uint64_t> ticks{ 0 }, tickWaits{ 0 }, stepStartWaits{ 0 }, stepStartNs{ 0 }, stepStartMaxNs{ 0 }, tickWaitNs{ 0 }, tickWaitMaxNs{ 0 }, quietMisses{ 0 }, mainLocksBeside{ 0 }, mainLockBesideNs{ 0 };
		};
		Stats g_stats;

		void ResetStats()
		{
			auto& s = g_stats;
			for (auto* a : { &s.steps, &s.stepNs, &s.stepMaxNs, &s.warm, &s.warmNs, &s.psi, &s.cellJobs, &s.cellNs, &s.ragdollJobs, &s.ragdollNs, &s.tailBesideSteps, &s.passes, &s.mainOnly,
					 &s.firstAfterStep, &s.firstWithLock, &s.gapNs, &s.waits, &s.waitNs, &s.waitMaxNs, &s.queued, &s.replaced, &s.direct, &s.applied, &s.dropped, &s.setMax, &s.applyNs,
					 &s.timeKept, &s.timeRestored, &s.driveTimeDiffers, &s.settersBeside, &s.drainEntries, &s.laneUs, &s.advanceUs, &s.capRaised, &s.tailSteps,
					 &s.gateWaits, &s.gateNs, &s.gateMaxNs, &s.gateTimeouts, &s.gateAtJoin, &s.gateIdle, &s.fronts, &s.frontWaits, &s.frontWaitNs, &s.frontWaitMaxNs, &s.ticks, &s.tickWaits, &s.stepStartWaits, &s.stepStartNs, &s.stepStartMaxNs,
					 &s.tickWaitNs, &s.tickWaitMaxNs, &s.quietMisses, &s.mainLocksBeside, &s.mainLockBesideNs })
				a->store(0, std::memory_order_relaxed);
			for (auto& h : s.waitHist)
				h.store(0, std::memory_order_relaxed);
			g_sites.Reset();
			g_watchHits.Reset();
		}

		// After a mark, a segment counts for this long, then stops until the next mark (crowd-anim's segments place NPCs 12 s in).
		constexpr double kSegmentSeconds = 10.0;
		std::atomic<bool> g_counting{ true };
		std::string g_segment = "start";
		bool g_segmentTimed = false;
		bool g_segmentDumped = false;
		std::chrono::steady_clock::time_point g_segmentStart = std::chrono::steady_clock::now();
		double g_segmentSeconds = 0.0;

		bool Counting() noexcept { return g_counting.load(std::memory_order_relaxed); }

		// ---- the main thread's first world lock after a lane release (S2's predicted waits) ----
		//
		// A split step would release the lane pass at the step's start, so the main thread's work after the release would run beside
		// the step. Its first world lock comes a gap after today's release; it would wait for what is left of the step proper.

		std::atomic<std::uint64_t> g_lastStepNs{ 0 };   // the last lane step's step proper
		std::uint64_t g_releaseNs = 0;                   // the main thread's return from a lane pass's frame-job wait
		bool g_firstPending = false;

		void FirstMainLock(std::uint64_t a_at, std::uintptr_t a_caller, Class a_class)
		{
			g_firstPending = false;
			if (!Counting())
				return;
			auto& s = g_stats;
			const auto gap = a_at > g_releaseNs ? a_at - g_releaseNs : 0;
			const auto step = g_lastStepNs.load(std::memory_order_relaxed);
			s.firstWithLock.fetch_add(1, std::memory_order_relaxed);
			s.gapNs.fetch_add(gap, std::memory_order_relaxed);
			const auto wait = step > gap ? step - gap : 0;
			const double ms = wait / 1e6;
			const std::size_t bucket = wait == 0 ? 0 : ms < 0.1 ? 1 : ms < 0.5 ? 2 : ms < 1.0 ? 3 : ms < 2.0 ? 4 : 5;
			s.waitHist[bucket].fetch_add(1, std::memory_order_relaxed);
			if (wait) {
				s.waits.fetch_add(1, std::memory_order_relaxed);
				s.waitNs.fetch_add(wait, std::memory_order_relaxed);
				AddMax(s.waitMaxNs, wait);
			}
			g_sites.Add(Key(a_caller, kFirstLock, Lane::MainOnlyPass(), a_class), wait);
		}

		// ---- the input set (S1) ----

		struct Entry
		{
			RE::bhkRigidBody* body = nullptr;
			float position[4]{};
			float rotation[4]{};
			float stepTime = 0.0f;  // the step time the call would have read
		};
		std::mutex g_setLock;
		std::vector<Entry> g_set;
		std::unordered_map<RE::bhkRigidBody*, std::uint32_t> g_setIndex;
		std::mutex g_releaseLock;
		std::vector<RE::bhkRigidBody*> g_release;

		/** @brief The lane step's time inputs, put back at its step's start. */
		struct StepTime
		{
			std::atomic<bool> valid{ false };
			float frameDelta = 0.0f, stepSize = 0.0f;
		};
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
			if (::GetCurrentThreadId() != g_mainThread && Lane::TailOutstanding())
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

		void ApplySet();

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
		bool g_gateNow = false;  // CS_HAVOK_ASYNC_GATE=now: the step starts as soon as no player phase runs

		void WakeWorld() noexcept
		{
			::WakeByAddressAll(&g_world);
		}

		/** @brief Waits while a_mask is set in the word; true if it waited. a_ns gets the time. */
		bool WaitWhile(std::uint32_t a_mask, std::uint64_t& a_ns) noexcept
		{
			auto s = g_world.load(std::memory_order_acquire);
			if (!(s & a_mask))
				return false;
			const auto start = NowNs();
			while (s & a_mask) {
				::WaitOnAddress(&g_world, &s, sizeof(s), 5);
				s = g_world.load(std::memory_order_acquire);
			}
			a_ns = NowNs() - start;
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

		/** @brief The tail's stepping thread: the step proper starts once no player phase, tick or read runs, or a join waits. */
		void AcquireStep() noexcept
		{
			std::uint64_t start = 0;
			for (auto s = g_world.load(std::memory_order_acquire);;) {
				if ((s & (kWorldFront | kWorldTick | kWorldQuiet | kWorldPlugin)) && !(s & kWorldJoining)) {
					if (!start)
						start = NowNs();
					::WaitOnAddress(&g_world, &s, sizeof(s), 1);
					s = g_world.load(std::memory_order_acquire);
					continue;
				}
				if (g_world.compare_exchange_weak(s, s | kWorldStep, std::memory_order_acq_rel, std::memory_order_acquire))
					break;
			}
			if (start && Counting()) {
				const auto ns = NowNs() - start;
				g_stats.stepStartWaits.fetch_add(1, std::memory_order_relaxed);
				g_stats.stepStartNs.fetch_add(ns, std::memory_order_relaxed);
				AddMax(g_stats.stepStartMaxNs, ns);
			}
		}

		/** @brief The step's hold ends: the main thread's player phase and tick may go on. */
		void EndStepHold() noexcept
		{
			if (g_world.fetch_and(~kWorldStep, std::memory_order_acq_rel) & kWorldStep)
				WakeWorld();
		}

		// ---- hooks ----

		/** @brief The step, bhkWorld vtable slot 0x32 (SE 76018 / AE 77851): (world, flags), flags 1 for a warm start. */
		struct Step
		{
			static std::uintptr_t thunk(std::uintptr_t a_world, std::uintptr_t a_flags, std::uintptr_t a_c, std::uintptr_t a_d)
			{
				if (t_stepDepth++ != 0) {
					// A nested world, inside the step.
					const auto result = func(a_world, a_flags, a_c, a_d);
					--t_stepDepth;
					return result;
				}
				const bool warm = (a_flags & 1) != 0;
				const bool tailStep = g_asyncSwitch && !warm && ::GetCurrentThreadId() != g_mainThread && Lane::TailOutstanding();
				if (tailStep)
					AcquireStep();
				t_inStep = true;
				g_worldLock.store(a_world + 0xC598, std::memory_order_relaxed);
				g_stepThread.store(::GetCurrentThreadId(), std::memory_order_release);
				// Under async the step reads its time through the lane's caves, so the globals stay the main passes' (their player phase
				// reads them while the step runs).
				if (g_queue) {
					if (!warm && !tailStep)
						RestoreStepTime();
					else if (tailStep)
						g_time.valid.store(false, std::memory_order_relaxed);
					ApplySet();
				}
				if (tailStep)
					Lane::StepProperBegins();
				const bool tail = Lane::TailOutstanding();
				const float advance = tailStep ? g_laneFrameDelta.load(std::memory_order_relaxed) : *g_frameDelta;
				const auto start = NowNs();
				const auto result = func(a_world, a_flags, a_c, a_d);
				const auto ns = NowNs() - start;
				g_stepThread.store(0, std::memory_order_release);
				t_inStep = false;
				--t_stepDepth;
				if (tailStep) {
					EndStepHold();
					Lane::StepProperEnds();
					if (Counting())
						g_stats.tailSteps.fetch_add(1, std::memory_order_relaxed);
				}
				if (!warm) {
					g_lastStepNs.store(ns, std::memory_order_relaxed);
					if (Counting() && Lane::GetMode() == Lane::Mode::Decoupled)
						g_stats.advanceUs.fetch_add(static_cast<std::uint64_t>(advance * 1e6f), std::memory_order_relaxed);
				}
				if (Counting()) {
					auto& s = g_stats;
					if (warm) {
						s.warm.fetch_add(1, std::memory_order_relaxed);
						s.warmNs.fetch_add(ns, std::memory_order_relaxed);
					} else {
						s.steps.fetch_add(1, std::memory_order_relaxed);
						s.stepNs.fetch_add(ns, std::memory_order_relaxed);
						AddMax(s.stepMaxNs, ns);
						if (tail)
							s.tailBesideSteps.fetch_add(1, std::memory_order_relaxed);
					}
				}
				return result;
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief hkpWorld::stepDeltaTime (SE 60562 / AE 61410): one psi step of the single-threaded path. */
		struct PsiStep
		{
			static std::uint32_t thunk(void* a_world, float a_seconds)
			{
				if (t_inStep && Counting())
					g_stats.psi.fetch_add(1, std::memory_order_relaxed);
				return func(a_world, a_seconds);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief A frame job: the Cell animations job (SE 38111 / AE 39067) or Ragdoll post physics (SE 38112 / AE 39068). */
		template <bool Ragdoll>
		struct TimedJob
		{
			static void thunk(void* a_data)
			{
				const auto start = NowNs();
				func(a_data);
				if (!Counting())
					return;
				const auto ns = NowNs() - start;
				(Ragdoll ? g_stats.ragdollJobs : g_stats.cellJobs).fetch_add(1, std::memory_order_relaxed);
				(Ragdoll ? g_stats.ragdollNs : g_stats.cellNs).fetch_add(ns, std::memory_order_relaxed);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief A keyframed body's drive to its node (SE 76268 / AE 78100): (body, position[3], rotation[4]). */
		struct Drive
		{
			static void thunk(RE::bhkRigidBody* a_body, const float* a_position, const float* a_rotation)
			{
				if (g_probes && Counting())
					g_sites.Add(Key(reinterpret_cast<std::uintptr_t>(_ReturnAddress()), kDrive, Beside(), ThreadClass()), 0);
				if (g_queue && !t_inStep && a_body && Record(a_body, a_position, a_rotation))
					return;
				++t_driveDepth;
				func(a_body, a_position, a_rotation);
				--t_driveDepth;
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		void ApplySet()
		{
			std::vector<Entry> entries;
			{
				std::scoped_lock lock(g_setLock);
				entries.swap(g_set);
				g_setIndex.clear();
			}
			if (entries.empty())
				return;
			const auto start = NowNs();
			const float now = StepTimeNow();
			std::uint64_t applied = 0, dropped = 0, differs = 0;
			for (auto& entry : entries) {
				if (!WorldOf(entry.body)) {
					++dropped;
					continue;
				}
				if (entry.stepTime != now)
					++differs;
				++t_driveDepth;
				Drive::func(entry.body, entry.position, entry.rotation);
				--t_driveDepth;
				++applied;
			}
			{
				std::scoped_lock lock(g_releaseLock);
				for (const auto& entry : entries)
					g_release.push_back(entry.body);
			}
			if (!Counting())
				return;
			auto& s = g_stats;
			s.applied.fetch_add(applied, std::memory_order_relaxed);
			s.dropped.fetch_add(dropped, std::memory_order_relaxed);
			s.driveTimeDiffers.fetch_add(differs, std::memory_order_relaxed);
			s.applyNs.fetch_add(NowNs() - start, std::memory_order_relaxed);
			AddMax(s.setMax, entries.size());
		}

		/** @brief Main thread, when no step runs: the set's references dropped (destructors run here, as the Garbage job's do). */
		void ReleaseApplied()
		{
			std::vector<RE::bhkRigidBody*> bodies;
			{
				std::scoped_lock lock(g_releaseLock);
				bodies.swap(g_release);
			}
			for (auto* body : bodies)
				body->DecRefCount();
		}

		/** @brief A body setter outside a drive: bhkRigidBody::SetLinearVelocity (SE 76259 / AE 78089) or SetAngularVelocity (SE 76260 / AE 78090). */
		template <Kind K>
		struct Setter
		{
			static void thunk(RE::bhkRigidBody* a_body, const void* a_value)
			{
				if (!t_driveDepth && Counting()) {
					const bool beside = Beside();
					if (beside)
						g_stats.settersBeside.fetch_add(1, std::memory_order_relaxed);
					if (g_probes)
						g_sites.Add(Key(reinterpret_cast<std::uintptr_t>(_ReturnAddress()), K, beside, ThreadClass()), 0);
				}
				func(a_body, a_value);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief bhkRigidBody's SetPositionAndRotation (vtable slot 0x37) on bhkRigidBody (N 0) and bhkRigidBodyT (N 1). */
		template <int N>
		struct SetPositionAndRotation
		{
			static void thunk(RE::bhkRigidBody* a_body, void* a_position, void* a_rotation)
			{
				if (!t_driveDepth && Counting()) {
					const bool beside = Beside();
					if (beside)
						g_stats.settersBeside.fetch_add(1, std::memory_order_relaxed);
					if (g_probes)
						g_sites.Add(Key(reinterpret_cast<std::uintptr_t>(_ReturnAddress()), kPositionRotation, beside, ThreadClass()), 0);
				}
				func(a_body, a_position, a_rotation);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief BSReadWriteLock::LockForRead (SE 66976 / AE 68233) or LockForWrite (SE 66977 / AE 68234): the world's lock only. */
		template <bool Write>
		struct Lock
		{
			static void thunk(void* a_lock)
			{
				if (reinterpret_cast<std::uintptr_t>(a_lock) != g_worldLock.load(std::memory_order_relaxed)) {
					func(a_lock);
					return;
				}
				const auto caller = t_helperCaller ? t_helperCaller : reinterpret_cast<std::uintptr_t>(_ReturnAddress());
				const auto start = NowNs();
				func(a_lock);
				const auto ns = NowNs() - start;
				++t_lockDepth;
				if (t_holdDepth[Write]++ == 0) {
					t_holdStart[Write] = start + ns;
					t_holdCaller[Write] = caller;
				}
				const bool beside = Beside();
				if (Counting()) {
					g_sites.Add(Key(caller, Write ? kWrite : kRead, beside, ThreadClass()), ns);
					if (beside && ::GetCurrentThreadId() == g_mainThread) {
						g_stats.mainLocksBeside.fetch_add(1, std::memory_order_relaxed);
						g_stats.mainLockBesideNs.fetch_add(ns, std::memory_order_relaxed);
						std::array<void*, 8> frames{};
						std::uint32_t hash = 0;
						::RtlCaptureStackBackTrace(1, static_cast<DWORD>(frames.size()), frames.data(), reinterpret_cast<PDWORD>(&hash));
						std::scoped_lock guard(g_besideLock);
						auto& entry = g_besideStacks[hash];
						entry.first = frames;
						++entry.second;
					}
				}
				if (g_firstPending && ::GetCurrentThreadId() == g_mainThread)
					FirstMainLock(start, caller, ThreadClass());
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief UnlockForRead (SE 66982 / AE 68239) or UnlockForWrite (SE 66983 / AE 68240). */
		template <bool Write>
		struct Unlock
		{
			static void thunk(void* a_lock)
			{
				if (t_lockDepth && reinterpret_cast<std::uintptr_t>(a_lock) == g_worldLock.load(std::memory_order_relaxed)) {
					--t_lockDepth;
					if (t_holdDepth[Write] && --t_holdDepth[Write] == 0 && Counting())
						g_sites.Add(Key(t_holdCaller[Write], Write ? kWriteHold : kReadHold, Beside(), ThreadClass()), NowNs() - t_holdStart[Write]);
				}
				func(a_lock);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief The world's lock helpers, enter read (SE 76092 / AE 77926) and enter write (SE 76094 / AE 77928): their callers name the use. */
		template <int N>
		struct LockHelper
		{
			static std::uintptr_t thunk(std::uintptr_t a, std::uintptr_t b, std::uintptr_t c, std::uintptr_t d)
			{
				const auto saved = t_helperCaller;
				t_helperCaller = reinterpret_cast<std::uintptr_t>(_ReturnAddress());
				const auto result = func(a, b, c, d);
				t_helperCaller = saved;
				return result;
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief A contact listener's ContactPointCallback (vtable slot 0): FOCollisionListener (K kContact) or bhkTelekinesisListener. */
		template <Kind K>
		struct Contact
		{
			static void thunk(void* a_this, const void* a_event)
			{
				if (Counting())
					g_sites.Add(Key(0, K, Beside(), ThreadClass()), 0);
				func(a_this, a_event);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief Actor::ProcessInWater (vtable slot 0x9C) on PlayerCharacter (Player true) and Character: the water phantoms' callback. */
		template <bool Player>
		struct InWater
		{
			static bool thunk(RE::Actor* a_actor, void* a_collidable, float a_height, float a_delta)
			{
				if (Counting())
					g_sites.Add(Key(0, Player ? kWaterPlayer : kWaterNpc, Beside(), ThreadClass()), 0);
				return func(a_actor, a_collidable, a_height, a_delta);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		/** @brief FOCollisionListener's collision damage drain (SE 25298 / AE 25818), from the end of the TES cell update (SE 13151 / AE 13291). */
		std::atomic<std::uintptr_t> g_drainPending{ 0 };  // async: the listener whose drain waits for the join

		struct DamageDrain
		{
			static void thunk(std::uintptr_t a_listener)
			{
				// Async: the drain applies collision damage, the player's included, which the main iteration reads; it runs at the join
				// (U-H1). The array keeps filling until then; the next step comes after the join.
				if (g_asyncSwitch && a_listener && ::GetCurrentThreadId() != g_mainThread && Lane::TailOutstanding()) {
					g_drainPending.store(a_listener, std::memory_order_release);
					return;
				}
				if (Counting() && a_listener) {
					g_sites.Add(Key(0, kDamageDrain, Beside(), ThreadClass()), 0);
					g_stats.drainEntries.fetch_add(*reinterpret_cast<const std::uint32_t*>(a_listener + 0x20), std::memory_order_relaxed);
				}
				func(a_listener);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		// ---- the data-breakpoint watch (CS_HAVOK_WATCH) ----

		struct Watch
		{
			bool on = false;
			std::atomic<bool> arming{ false };
			std::atomic<std::uint64_t> threads{ 0 }, arms{ 0 };
			std::chrono::steady_clock::time_point next{};
			std::array<std::uintptr_t, 4> addresses{};
		};
		Watch g_watch;
		constexpr const char* kWatchNames[4] = { "player controller phantom", "player body", "NPC body", "Havok step time" };

		LONG CALLBACK OnWatchTrap(EXCEPTION_POINTERS* a_info)
		{
			if (a_info->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP)
				return EXCEPTION_CONTINUE_SEARCH;
			auto* context = a_info->ContextRecord;
			const auto which = context->Dr6 & 0xF;
			if (!which)
				return EXCEPTION_CONTINUE_SEARCH;
			context->Dr6 = 0;
			if (Counting()) {
				const std::uint32_t index = (which & 1) ? 0 : (which & 2) ? 1 : (which & 4) ? 2 : 3;
				// The flag is "holds the world lock" (or is the step).
				g_watchHits.Add(Key(static_cast<std::uintptr_t>(context->Rip), index, t_lockDepth != 0 || t_inStep, ThreadClass()), 0);
			}
			return EXCEPTION_CONTINUE_EXECUTION;
		}

		/** @brief A hkpRigidBody's translation (hkpEntity +0x150 motion, +0x20 motion state, +0x30 translation). */
		std::uintptr_t BodyTranslation(RE::bhkRigidBody* a_body)
		{
			auto* hk = a_body ? a_body->referencedObject.get() : nullptr;
			return hk ? reinterpret_cast<std::uintptr_t>(hk) + 0x1A0 : 0;
		}

		void CollectBodies(RE::NiAVObject* a_object, std::vector<RE::bhkRigidBody*>& a_out, std::size_t a_limit, int a_depth = 0)
		{
			if (!a_object || a_out.size() >= a_limit || a_depth > 32)
				return;
			if (auto* collision = a_object->GetCollisionObject()) {
				if (auto* body = collision->body.get() ? skyrim_cast<RE::bhkRigidBody*>(collision->body.get()) : nullptr)
					a_out.push_back(body);
			}
			if (auto* node = a_object->AsNode()) {
				for (auto& child : node->GetChildren())
					CollectBodies(child.get(), a_out, a_limit, a_depth + 1);
			}
		}

		/** @brief Main thread: the watched addresses now. */
		std::array<std::uintptr_t, 4> WatchAddresses()
		{
			std::array<std::uintptr_t, 4> out{};
			auto* player = RE::PlayerCharacter::GetSingleton();
			if (player) {
				if (auto* proxy = skyrim_cast<RE::bhkCharProxyController*>(player->GetCharController())) {
					if (auto* hk = proxy->proxy.referencedObject.get())
						if (const auto phantom = *reinterpret_cast<std::uintptr_t*>(reinterpret_cast<std::uintptr_t>(hk) + 0x80))
							out[0] = phantom + 0x120;  // hkpShapePhantom +0xF0 motion state, +0x30 translation
				}
				std::vector<RE::bhkRigidBody*> bodies;
				CollectBodies(player->Get3D(false), bodies, 1);
				if (!bodies.empty())
					out[1] = BodyTranslation(bodies[0]);
			}
			if (auto* lists = RE::ProcessLists::GetSingleton()) {
				for (auto& handle : lists->highActorHandles) {
					auto actor = handle.get();
					if (!actor || actor.get() == player || !actor->Get3D())
						continue;
					std::vector<RE::bhkRigidBody*> bodies;
					CollectBodies(actor->Get3D(), bodies, 1);
					if (!bodies.empty()) {
						out[2] = BodyTranslation(bodies[0]);
						break;
					}
				}
			}
			out[3] = reinterpret_cast<std::uintptr_t>(g_frameDelta);
			return out;
		}

		/** @brief On its own thread: the data breakpoints on every thread of the process, the main one included. */
		void ArmWatch(std::array<std::uintptr_t, 4> a_addresses)
		{
			const DWORD self = ::GetCurrentThreadId();
			const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
			std::uint64_t armed = 0;
			if (snapshot != INVALID_HANDLE_VALUE) {
				THREADENTRY32 entry{ .dwSize = sizeof(entry) };
				const DWORD process = GetCurrentProcessId();
				for (BOOL ok = Thread32First(snapshot, &entry); ok; ok = Thread32Next(snapshot, &entry)) {
					if (entry.th32OwnerProcessID != process || entry.th32ThreadID == self)
						continue;
					const HANDLE thread = OpenThread(THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_SUSPEND_RESUME, FALSE, entry.th32ThreadID);
					if (!thread)
						continue;
					if (SuspendThread(thread) != static_cast<DWORD>(-1)) {
						CONTEXT context{};
						context.ContextFlags = CONTEXT_DEBUG_REGISTERS;
						if (GetThreadContext(thread, &context)) {
							DWORD64 dr7 = 0;
							for (std::uint32_t i = 0; i < 4; ++i) {
								const auto address = a_addresses[i] & ~std::uintptr_t{ 3 };
								(&context.Dr0)[i] = address;
								if (address)
									dr7 |= (1ull << (2 * i)) | (0xFull << (16 + 4 * i));  // local enable; read or write (11), 4 bytes (11)
							}
							context.Dr7 = dr7;
							if (SetThreadContext(thread, &context))
								++armed;
						}
						ResumeThread(thread);
					}
					CloseHandle(thread);
				}
				CloseHandle(snapshot);
			}
			g_watch.threads.store(armed, std::memory_order_relaxed);
			g_watch.arms.fetch_add(1, std::memory_order_relaxed);
			g_watch.arming.store(false, std::memory_order_release);
		}

		void MaybeArmWatch()
		{
			if (!g_watch.on || g_watch.arming.load(std::memory_order_acquire))
				return;
			const auto now = std::chrono::steady_clock::now();
			if (now < g_watch.next)
				return;
			g_watch.next = now + std::chrono::seconds(5);
			g_watch.addresses = WatchAddresses();
			g_watch.arming.store(true, std::memory_order_release);
			std::thread(ArmWatch, g_watch.addresses).detach();
		}

		// ---- the report ----

		std::string Where(std::uintptr_t a_address)
		{
			if (!a_address)
				return "-";
			const auto base = REL::Module::get().base();
			if (a_address >= base && a_address < base + 0x4000000)
				return fmt::format("{:#x}", a_address - base + 0x140000000);
			HMODULE module = nullptr;
			char name[MAX_PATH] = "?";
			if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCSTR>(a_address), &module))
				GetModuleFileNameA(module, name, MAX_PATH);
			std::string_view file(name);
			if (const auto slash = file.find_last_of("\\/"); slash != std::string_view::npos)
				file = file.substr(slash + 1);
			return fmt::format("{}+{:#x}", file, a_address - reinterpret_cast<std::uintptr_t>(module));
		}

		struct Row
		{
			std::uint64_t key, count, ns;
		};

		std::vector<Row> Rows(const Table& a_table)
		{
			std::vector<Row> rows;
			for (const auto& slot : a_table.slots) {
				const auto key = slot.key.load(std::memory_order_relaxed);
				const auto count = slot.count.load(std::memory_order_relaxed);
				if (key && count)
					rows.push_back({ key, count, slot.ns.load(std::memory_order_relaxed) });
			}
			std::ranges::sort(rows, [](const Row& a, const Row& b) { return a.count > b.count; });
			return rows;
		}

		void Dump(std::string_view a_why)
		{
			const double seconds = g_segmentTimed ? (std::min)(g_segmentSeconds, kSegmentSeconds) :
			                                        std::chrono::duration<double>(std::chrono::steady_clock::now() - g_segmentStart).count();
			const auto& s = g_stats;
			const auto per = [](std::uint64_t a_ns, std::uint64_t a_n) { return a_n ? a_ns / 1e6 / a_n : 0.0; };
			const auto steps = s.steps.load();
			logger::info("[Physics] segment '{}' ({}; {:.1f} s counted): {} steps ({:.1f}/s), step {:.3f} ms (max {:.3f}), {:.2f} psi steps a step, {} steps with a tail beside; "
						 "Cell animations {:.3f} ms ({} jobs), Ragdoll post physics {:.3f} ms ({} jobs); warm starts {} ({:.3f} ms); now: psi step {:.5f} s, step advance {:.5f} s",
				g_segment, a_why, seconds, steps, seconds > 0 ? steps / seconds : 0.0, per(s.stepNs.load(), steps), s.stepMaxNs.load() / 1e6,
				steps ? static_cast<double>(s.psi.load()) / steps : 0.0, s.tailBesideSteps.load(), per(s.cellNs.load(), s.cellJobs.load()), s.cellJobs.load(),
				per(s.ragdollNs.load(), s.ragdollJobs.load()), s.ragdollJobs.load(), s.warm.load(), per(s.warmNs.load(), s.warm.load()), *g_stepSize, *g_frameDelta);
			const auto mainOnly = s.mainOnly.load();
			logger::info("[Physics] segment '{}' fronts: {} passes, {} main-only; {} lane releases, {} followed by a main-thread world lock (gap {:.3f} ms); "
						 "a split step would wait {} times, {:.3f} ms mean, {:.3f} ms max, {:.4f} ms a main-only pass; waits 0/<0.1/<0.5/<1/<2/>=2 ms: {}/{}/{}/{}/{}/{}",
				g_segment, s.passes.load(), mainOnly, s.firstAfterStep.load(), s.firstWithLock.load(), per(s.gapNs.load(), s.firstWithLock.load()), s.waits.load(),
				per(s.waitNs.load(), s.waits.load()), s.waitMaxNs.load() / 1e6, per(s.waitNs.load(), mainOnly), s.waitHist[0].load(), s.waitHist[1].load(), s.waitHist[2].load(),
				s.waitHist[3].load(), s.waitHist[4].load(), s.waitHist[5].load());
			logger::info("[Physics] segment '{}' input set ({}): {} drives queued, {} replaced, {} direct (no world), {} applied ({:.3f} ms a step), {} dropped, at most {} a step; "
						 "{} applied with another step time than the call would have read; step time kept {} times, put back {}; body setters beside a step {}; collision damage entries drained {}; "
						 "decoupled lane steps {:.3f} s, the steps advanced {:.3f} s, cap raised {} times",
				g_segment, g_queue ? "on" : "off", s.queued.load(), s.replaced.load(), s.direct.load(), s.applied.load(), per(s.applyNs.load(), steps), s.dropped.load(), s.setMax.load(),
				s.driveTimeDiffers.load(), s.timeKept.load(), s.timeRestored.load(), s.settersBeside.load(), s.drainEntries.load(), s.laneUs.load() / 1e6,
				s.advanceUs.load() / 1e6, s.capRaised.load());
			if (g_asyncSwitch) {
				logger::info(
					"[Physics] segment '{}' async ({}): {} steps in the tail; their start waited {} times ({:.3f} ms mean, {:.3f} ms max, {} cut short at 200 ms, "
					"{} opened by a join, {} by an idle main thread); player phases {} ({} waited, {:.4f} ms a pass, {:.3f} ms mean, {:.3f} ms max); main ticks {} ({} waited, {:.4f} ms a pass, "
					"{:.3f} ms mean, {:.3f} ms max); the step proper waited for a player phase or tick {} times ({:.3f} ms mean, {:.3f} ms max); Havok reads skipped beside a step {}; main-thread world locks beside a step {} ({:.3f} ms, probes only)",
					g_segment, g_asyncOn.load() ? "on" : "off: an unchecked Havok plugin is loaded", s.tailSteps.load(), s.gateWaits.load(), per(s.gateNs.load(), s.gateWaits.load()),
					s.gateMaxNs.load() / 1e6, s.gateTimeouts.load(), s.gateAtJoin.load(), s.gateIdle.load(), s.fronts.load(), s.frontWaits.load(), per(s.frontWaitNs.load(), s.fronts.load()),
					per(s.frontWaitNs.load(), s.frontWaits.load()), s.frontWaitMaxNs.load() / 1e6, s.ticks.load(), s.tickWaits.load(), per(s.tickWaitNs.load(), s.ticks.load()),
					per(s.tickWaitNs.load(), s.tickWaits.load()), s.tickWaitMaxNs.load() / 1e6, s.stepStartWaits.load(), per(s.stepStartNs.load(), s.stepStartWaits.load()), s.stepStartMaxNs.load() / 1e6, s.quietMisses.load(), s.mainLocksBeside.load(), s.mainLockBesideNs.load() / 1e6);
			}
			if (g_probes) {
				// By kind and thread class.
				std::array<std::array<std::uint64_t, kClasses>, kKinds> counts{};
				std::array<std::array<std::uint64_t, kClasses>, kKinds> beside{};
				std::array<std::array<std::uint64_t, kClasses>, kKinds> ns{};
				const auto rows = Rows(g_sites);
				for (const auto& row : rows) {
					const auto kind = (row.key >> 4) & 0xF;
					const auto cls = row.key & 7;
					if (kind >= kKinds || cls >= kClasses)
						continue;
					counts[kind][cls] += row.count;
					ns[kind][cls] += row.ns;
					if (row.key & 8)
						beside[kind][cls] += row.count;
				}
				for (std::uint32_t k = 0; k < kKinds; ++k) {
					std::string line;
					for (std::uint32_t c = 0; c < kClasses; ++c)
						if (counts[k][c])
							line += fmt::format("{}{} {} ({} beside a step{})", line.empty() ? "" : ", ", kClassNames[c], counts[k][c], beside[k][c],
								k <= kWrite    ? fmt::format(", wait {:.3f} ms", ns[k][c] / 1e6) :
								k >= kReadHold ? fmt::format(", held {:.3f} ms", ns[k][c] / 1e6) :
												 std::string{});
					if (!line.empty())
						logger::info("[Physics] segment '{}' {}: {}", g_segment, kKindNames[k], line);
				}
				std::string top;
				std::size_t shown = 0;
				for (const auto& row : rows) {
					const auto kind = (row.key >> 4) & 0xF;
					if (kind > kPositionRotation && kind != kFirstLock && kind != kWriteHold)
						continue;
					top += fmt::format("\n  {} {} {}{}: {} ({:.3f} ms)", Where(static_cast<std::uintptr_t>(row.key >> 12)), kKindNames[kind], kClassNames[row.key & 7],
						(row.key & 8) ? (kind == kFirstLock ? " main-only pass" : " beside") : "", row.count, row.ns / 1e6);
					if (++shown == 60)
						break;
				}
				logger::info("[Physics] segment '{}' sites ({} lost):{}", g_segment, g_sites.lost.load(), top);
				std::string mainBeside;
				for (const auto& row : rows) {
					const auto kind = (row.key >> 4) & 0xF;
					const auto cls = row.key & 7;
					if ((row.key & 8) && (kind == kRead || kind == kWrite) && (cls == kMainFront || cls == kMainTick))
						mainBeside += fmt::format("\n  {} {} {}: {} ({:.3f} ms)", Where(static_cast<std::uintptr_t>(row.key >> 12)), kKindNames[kind], kClassNames[cls], row.count, row.ns / 1e6);
				}
				{
					std::scoped_lock guard(g_besideLock);
					for (const auto& [hash, entry] : g_besideStacks) {
						mainBeside += fmt::format("\n  stack x{}:", entry.second);
						for (auto* frame : entry.first)
							if (frame)
								mainBeside += " " + Where(reinterpret_cast<std::uintptr_t>(frame));
					}
					g_besideStacks.clear();
				}
				if (!mainBeside.empty())
					logger::info("[Physics] segment '{}' main-thread world locks beside a step:{}", g_segment, mainBeside);
				std::string others;
				{
					std::scoped_lock lock(g_otherLock);
					for (const auto& [id, name] : g_others)
						others += fmt::format("{}{} '{}'", others.empty() ? "" : ", ", id, name);
				}
				logger::info("[Physics] segment '{}' threads in the other class: {}", g_segment, others.empty() ? "none" : others);
			}
			if (g_watch.on) {
				std::string hits;
				std::size_t shown = 0;
				for (const auto& row : Rows(g_watchHits)) {
					const auto index = (row.key >> 4) & 0xF;
					hits += fmt::format("\n  {} {} {} {}: {}", Where(static_cast<std::uintptr_t>(row.key >> 12)), index < 4 ? kWatchNames[index] : "?", kClassNames[row.key & 7],
						(row.key & 8) ? "locked" : "UNLOCKED", row.count);
					if (++shown == 80)
						break;
				}
				logger::info("[Physics] segment '{}' watch ({} arms, {} threads; addresses {:#x} {:#x} {:#x} {:#x}):{}", g_segment, g_watch.arms.load(), g_watch.threads.load(),
					g_watch.addresses[0], g_watch.addresses[1], g_watch.addresses[2], g_watch.addresses[3], hits);
			}
			PhysicsCost::Report(g_segment);
			g_segmentDumped = true;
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
						AddMax(g_stats.tickWaitMaxNs, ns);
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
				g_tickEndNs.store(NowNs(), std::memory_order_relaxed);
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
			g_releaseNs = NowNs();
			g_firstPending = true;
			if (Counting())
				g_stats.firstAfterStep.fetch_add(1, std::memory_order_relaxed);
		}

		/** @brief "physics.bodies=<label>": every non-fixed body of the references within 4000 units, sorted, with a hash. */
		bool LogBodies(const std::string& a_label, std::string& a_error)
		{
			auto* player = RE::PlayerCharacter::GetSingleton();
			auto* tes = RE::TES::GetSingleton();
			auto* cell = player ? player->GetParentCell() : nullptr;
			auto* world = cell ? cell->GetbhkWorld() : nullptr;
			if (!player || !tes || !world) {
				a_error = "no player, cell or Havok world";
				return false;
			}
			struct Body
			{
				std::uint32_t form;
				std::uint32_t index;
				std::uint32_t type;
				float x, y, z;
			};
			std::vector<Body> bodies;
			auto* lock = reinterpret_cast<RE::BSReadWriteLock*>(reinterpret_cast<std::uintptr_t>(world) + 0xC598);
			lock->LockForRead();
			tes->ForEachReferenceInRange(player, 4000.0f, [&](RE::TESObjectREFR* a_ref) {
				std::vector<RE::bhkRigidBody*> found;
				CollectBodies(a_ref ? a_ref->Get3D() : nullptr, found, 64);
				for (std::uint32_t i = 0; i < found.size(); ++i) {
					const auto at = BodyTranslation(found[i]);
					if (!at)
						continue;
					const auto type = *reinterpret_cast<const std::uint8_t*>(reinterpret_cast<std::uintptr_t>(found[i]->referencedObject.get()) + 0x150 + 0x10);
					if (type == 5)  // fixed
						continue;
					const auto* p = reinterpret_cast<const float*>(at);
					bodies.push_back({ a_ref->GetFormID(), i, type, p[0], p[1], p[2] });
				}
				return RE::BSContainer::ForEachResult::kContinue;
			});
			lock->UnlockForRead();
			std::ranges::sort(bodies, [](const Body& a, const Body& b) { return a.form != b.form ? a.form < b.form : a.index < b.index; });
			std::uint64_t hash = 1469598103934665603ull;
			std::string lines;
			for (const auto& body : bodies) {
				for (const float v : { body.x, body.y, body.z }) {
					hash ^= std::bit_cast<std::uint32_t>(v);
					hash *= 1099511628211ull;
				}
				lines += fmt::format("\n  {:08X}#{} type {} {:.5f} {:.5f} {:.5f}", body.form, body.index, body.type, body.x, body.y, body.z);
			}
			logger::info("[Physics] bodies '{}': {} bodies, hash {:016x}{}", a_label, bodies.size(), hash, lines);
			return true;
		}
	}

	Split GetSplit() noexcept
	{
		static const Split split = ReadSplit();
		return split;
	}

	bool StepRunning() noexcept
	{
		return g_installed && Beside();
	}

	bool InSegment() noexcept
	{
		return g_counting.load(std::memory_order_relaxed);
	}

	bool QueueOn() noexcept
	{
		const auto split = GetSplit();
		return split == Split::Queue || split == Split::Async;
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
			AddMax(g_stats.frontWaitMaxNs, waitedNs);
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
		const auto start = NowNs();
		bool waited = false, cut = false, joined = false, idled = false;
		for (auto s = g_world.load(std::memory_order_acquire);;) {
			// Idle: the main thread sleeps in the update-rate cap, or a tick ended after the release and no player phase began for a while.
			const bool idle = (s & kWorldIdle) ||
			                  (g_tickEnds.load(std::memory_order_acquire) != ticks && NowNs() - g_tickEndNs.load(std::memory_order_relaxed) > kIdleAfterTickNs);
			const bool due = (s & kWorldJoining) || g_gateNow || g_frontEnds.load(std::memory_order_acquire) != ends || idle || cut;
			if (due && !(s & kWorldFront)) {
				joined = (s & kWorldJoining) != 0;
				idled = idle && !joined && g_frontEnds.load(std::memory_order_relaxed) == ends;
				break;
			}
			waited = true;
			// A main thread that runs no player phase (a long load, a hang elsewhere) does not hold the step for ever.
			if (!cut && NowNs() - start > 200'000'000ull)
				cut = true;
			::WaitOnAddress(&g_world, &s, sizeof(s), 1);
			s = g_world.load(std::memory_order_acquire);
		}
		if (!Counting() || !waited)
			return;
		const auto ns = NowNs() - start;
		g_stats.gateWaits.fetch_add(1, std::memory_order_relaxed);
		g_stats.gateNs.fetch_add(ns, std::memory_order_relaxed);
		AddMax(g_stats.gateMaxNs, ns);
		if (cut)
			g_stats.gateTimeouts.fetch_add(1, std::memory_order_relaxed);
		if (joined)
			g_stats.gateAtJoin.fetch_add(1, std::memory_order_relaxed);
		if (idled)
			g_stats.gateIdle.fetch_add(1, std::memory_order_relaxed);
	}

	void StepWindowClose() noexcept
	{
		EndStepHold();
	}

	void AtJoin()
	{
		if (const auto listener = g_drainPending.exchange(0, std::memory_order_acq_rel))
			DamageDrain::thunk(listener);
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
		 * @brief Gives a decoupled lane step its whole time in the Havok step, whatever CS_HAVOK_SPLIT is.
		 *
		 * Why it exists: Havok splits each step into at most uMaxNumPhysicsStepsPerUpdate psi steps, each no longer than the step
		 * size. SSE Display Tweaks sets that size (fMaxTime) from the main passes' frame time. A decoupled lane step covers several
		 * main passes, so its time is longer than the cap allows: Havok drops the rest into the carry, and the main-only passes'
		 * own SetFrameDelta calls spend it. Physics then ran 20-25% slow (10 s of lane time advanced the world 7.5-8 s; havokq.md).
		 * The lane step takes its whole time in the same number of psi steps, as the engine would at the lane's rate, with each
		 * psi step at most 1/30 s. On by default; CS_HAVOK_KEEP_STEP_TIME=0 restores the engine's cap.
		 */
		void KeepLaneStepTime() noexcept
		{
			static const bool s_on = Switches::Value("CS_HAVOK_KEEP_STEP_TIME") != "0";
			static const bool s_supported = [] {
				const auto version = REL::Module::get().version();
				return !REL::Module::IsVR() && (version == REL::Version(1, 6, 1170, 0) || version == REL::Version(1, 5, 97, 0));
			}();
			if (!s_on || !s_supported)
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

	void Install()
	{
		const auto split = GetSplit();
		if ((split == Split::Off && !PhysicsCost::TimingWanted()) || REL::Module::IsVR())
			return;
		const auto version = REL::Module::get().version();
		if (version != REL::Version(1, 6, 1170, 0) && version != REL::Version(1, 5, 97, 0)) {
			logger::info("[Physics] runtime {} is not AE 1.6.1170 or SE 1.5.97: CS_HAVOK_SPLIT and the Havok cost switches are ignored", version.string());
			return;
		}
		// The step's cost pieces (S3): before the lane, so the lease's tick wait runs before the lane's Player3D.
		PhysicsCost::Install();
		g_mainThread = ::GetCurrentThreadId();
		g_asyncSwitch = split == Split::Async;
		g_gateNow = Switches::EqualsNoCase("CS_HAVOK_ASYNC_GATE", "now");
		g_queue = QueueOn();
		g_probes = split == Split::Observe || Switches::On("CS_HAVOK_PROBES");
		g_frameDelta = reinterpret_cast<float*>(REL::RelocationID(512261, 389089).address());
		g_stepSize = reinterpret_cast<float*>(REL::RelocationID(512263, 389091).address());
		g_carry = reinterpret_cast<float*>(REL::RelocationID(525047, 411517).address());
		g_maxSteps = reinterpret_cast<const std::uint32_t*>(REL::RelocationID(512291, 389139).address());

		bool ok = true;
		const auto detour = [&]<class T>(T*, REL::RelocationID a_id) {
			stl::detour_thunk<T>(a_id);
			ok = ok && T::func.address() != 0;
		};
		detour(static_cast<Step*>(nullptr), REL::RelocationID(76018, 77851));
		detour(static_cast<PsiStep*>(nullptr), REL::RelocationID(60562, 61410));
		detour(static_cast<TimedJob<false>*>(nullptr), REL::RelocationID(38111, 39067));
		detour(static_cast<TimedJob<true>*>(nullptr), REL::RelocationID(38112, 39068));
		detour(static_cast<Drive*>(nullptr), REL::RelocationID(76268, 78100));
		detour(static_cast<Setter<kLinearVelocity>*>(nullptr), REL::RelocationID(76259, 78089));
		detour(static_cast<Setter<kAngularVelocity>*>(nullptr), REL::RelocationID(76260, 78090));
		detour(static_cast<DamageDrain*>(nullptr), REL::RelocationID(25298, 25818));
		if (g_probes) {
			detour(static_cast<Lock<false>*>(nullptr), REL::RelocationID(66976, 68233));
			detour(static_cast<Lock<true>*>(nullptr), REL::RelocationID(66977, 68234));
			detour(static_cast<Unlock<false>*>(nullptr), REL::RelocationID(66982, 68239));
			detour(static_cast<Unlock<true>*>(nullptr), REL::RelocationID(66983, 68240));
			detour(static_cast<LockHelper<0>*>(nullptr), REL::RelocationID(76092, 77926));
			detour(static_cast<LockHelper<1>*>(nullptr), REL::RelocationID(76094, 77928));
		}
		{
			REL::Relocation<std::uintptr_t> body{ RE::VTABLE_bhkRigidBody[0] };
			SetPositionAndRotation<0>::func = body.write_vfunc(0x37, SetPositionAndRotation<0>::thunk);
			REL::Relocation<std::uintptr_t> bodyT{ RE::VTABLE_bhkRigidBodyT[0] };
			SetPositionAndRotation<1>::func = bodyT.write_vfunc(0x37, SetPositionAndRotation<1>::thunk);
		}
		if (!ok) {
			// The detours that did go in pass through; the input set must not run on a partial set of hooks.
			logger::error("[Physics] a Havok hook could not be installed; CS_HAVOK_SPLIT runs as observe without the input set");
			g_queue = false;
			g_asyncSwitch = false;
		}
		// Before the lane's sync point (Physics installs first): the lane pass's release and the pass's kind are still this pass's.
		RenderGraph::Engine::MainTick::AddFirst("the Havok split's tick front", [] {
			AtLaneRelease();
			AtTickFront();
		});
		RenderGraph::Engine::MainTick::Add("the Havok split's tick end", AtTickEnd);
		// The input set's references drop where no tail runs beside the main thread.
		RenderGraph::Engine::MainTick::AddIdle("the Havok input set's release", [] {
			if (g_queue)
				ReleaseApplied();
		});
		::Testing::RegisterExitReport([] {
			if (!g_segmentDumped || Counting())
				Dump("at exit");
		});
		g_installed = true;
		logger::info("[Physics] CS_HAVOK_SPLIT={}: {}{}", split == Split::Off ? "off (timings only)" : split == Split::Observe ? "observe" :
																								   split == Split::Queue       ? "queue" :
																																 "async",
			g_queue ? "keyframed drives and the lane step's time go through the input set" : "probes only", g_probes && g_queue ? ", with S0's probes" : "");
		if (g_asyncSwitch)
			logger::info("[Physics] async: a decoupled overlapped lane step runs its Havok step in the tail, started after the next player phase ({})",
				g_gateNow ? "CS_HAVOK_ASYNC_GATE=now: as soon as no player phase runs" : "default");
	}

	void OnDataLoaded()
	{
		// The body log reads the world under its lock and hooks nothing, so off has it too: physics-parity compares off with queue.
		if (!REL::Module::IsVR())
			::Testing::RegisterFeatureCommand("physics", "bodies", [](const std::string& a_arg, std::string& a_error) { return LogBodies(a_arg, a_error); });
		if (!g_installed)
			return;
		const auto setting = [](const char* a_name) -> std::string {
			auto* s = RE::GetINISetting(a_name);
			return s ? std::to_string(s->GetInteger()) : std::string("?");
		};
		logger::info("[Physics] iSimType:HAVOK {}, iNumThreads:HAVOK {}, bUseWorldLock:HAVOK {}", setting("iSimType:HAVOK"), setting("iNumThreads:HAVOK"),
			RE::GetINISetting("bUseWorldLock:HAVOK") ? (RE::GetINISetting("bUseWorldLock:HAVOK")->GetBool() ? "1" : "0") : "?");
		PhysicsCost::OnDataLoaded();
		if (g_asyncSwitch) {
			// U-H3: plugins that use the Havok world from their own threads or hooks and were not checked against a step beside the
			// main passes. While one is loaded, async acts as queue. The default list comes from the Compat registry;
			// CS_HAVOK_ASYNC_BLOCK replaces it (';'-separated DLL names, "none" for none).
			const std::string list(Switches::Value("CS_HAVOK_ASYNC_BLOCK"));
			std::string loaded;
			if (list.empty()) {
				for (const auto mod : Compat::HavokAsyncBlock()) {
					if (Compat::IsLoaded(mod))
						loaded += (loaded.empty() ? "" : ", ") + std::string(Compat::Name(mod));
				}
			} else if (list != "none") {
				for (std::size_t at = 0; at < list.size();) {
					const auto end = (std::min)(list.find(';', at), list.size());
					const auto name = list.substr(at, end - at);
					if (!name.empty() && ::GetModuleHandleA(name.c_str()))
						loaded += (loaded.empty() ? "" : ", ") + name;
					at = end + 1;
				}
			}
			// Precision runs beside the step only through its compat hooks (Compat/Precision.h); without them async acts as queue.
			if (Compat::IsLoaded(Compat::Mod::Precision) && !Compat::Precision::InstallAsync())
				loaded += std::string(loaded.empty() ? "" : ", ") + "Precision (its compat hooks are not in)";
			g_asyncOn.store(loaded.empty(), std::memory_order_release);
			if (loaded.empty())
				logger::info("[Physics] async on: no unchecked Havok plugin is loaded");
			else
				logger::warn("[Physics] async acts as queue: {} use the Havok world and are not checked against a step in the tail (U-H3)", loaded);
		}
		if (!g_probes)
			return;
		{
			REL::Relocation<std::uintptr_t> vtbl{ RE::VTABLE_FOCollisionListener[0] };
			Contact<kContact>::func = vtbl.write_vfunc(0, Contact<kContact>::thunk);
		}
		{
			REL::Relocation<std::uintptr_t> vtbl{ RE::VTABLE_bhkTelekinesisListener[0] };
			Contact<kTelekinesis>::func = vtbl.write_vfunc(0, Contact<kTelekinesis>::thunk);
		}
		{
			REL::Relocation<std::uintptr_t> vtbl{ RE::VTABLE_PlayerCharacter[0] };
			InWater<true>::func = vtbl.write_vfunc(0x9C, InWater<true>::thunk);
		}
		{
			REL::Relocation<std::uintptr_t> vtbl{ RE::VTABLE_Character[0] };
			InWater<false>::func = vtbl.write_vfunc(0x9C, InWater<false>::thunk);
		}
		if (Switches::On("CS_HAVOK_WATCH")) {
			if (Switches::On("CS_SIM_LANE_WATCH"))
				logger::warn("[Physics] CS_HAVOK_WATCH is off: CS_SIM_LANE_WATCH uses the debug registers");
			else if (!AddVectoredExceptionHandler(1, &OnWatchTrap))
				logger::warn("[Physics] CS_HAVOK_WATCH: no vectored handler");
			else {
				g_watch.on = true;
				g_watch.next = std::chrono::steady_clock::now() + std::chrono::seconds(20);
			}
		}
	}
}
