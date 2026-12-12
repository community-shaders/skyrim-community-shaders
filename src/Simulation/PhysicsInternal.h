// Declarations shared by the Havok world split's files: Physics.cpp (state, input set, the world word, public API),
// PhysicsHooks.cpp (the hooks and the install) and PhysicsProbes.cpp (thread classes, site table, watch, reports).
// Internal to src/Simulation.

#pragma once

#include "Simulation/Physics.h"
#include "Utils/Hash.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace Simulation::Physics
{
	namespace detail
	{
		extern bool g_installed;
		extern bool g_probes;
		extern bool g_queue;
		extern bool g_asyncSwitch;
		extern std::atomic<bool> g_asyncOn;
		extern float* g_frameDelta;
		extern float* g_stepSize;
		extern thread_local bool t_inStep;
		extern thread_local std::uint32_t t_lockDepth;
		extern std::atomic<DWORD> g_stepThread;
		extern bool g_mainTick;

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

		Class ThreadClass() noexcept;
		bool Beside() noexcept;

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
				const auto h = Util::FibonacciHash(a_key, kBits);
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
		extern Table g_sites;
		extern Table g_watchHits;
		extern std::mutex g_besideLock;
		extern std::unordered_map<std::uint64_t, std::pair<std::array<void*, 8>, std::uint64_t>> g_besideStacks;

		struct Stats
		{
			std::atomic<std::uint64_t> steps{ 0 }, stepNs{ 0 }, stepMaxNs{ 0 }, warm{ 0 }, warmNs{ 0 }, psi{ 0 };
			std::atomic<std::uint64_t> cellJobs{ 0 }, cellNs{ 0 }, ragdollJobs{ 0 }, ragdollNs{ 0 };
			std::atomic<std::uint64_t> tailBesideSteps{ 0 };
			// Main-only passes' fronts against a split step: the waits an overlapped step would cause.
			std::atomic<std::uint64_t> passes{ 0 }, mainOnly{ 0 }, firstAfterStep{ 0 }, firstWithLock{ 0 }, gapNs{ 0 };
			std::atomic<std::uint64_t> waits{ 0 }, waitNs{ 0 }, waitMaxNs{ 0 };
			std::array<std::atomic<std::uint64_t>, 6> waitHist{};  // 0, <0.1, <0.5, <1, <2, >=2 ms
			// The input set.
			std::atomic<std::uint64_t> queued{ 0 }, replaced{ 0 }, direct{ 0 }, applied{ 0 }, dropped{ 0 }, setMax{ 0 }, applyNs{ 0 };
			std::atomic<std::uint64_t> timeKept{ 0 }, timeRestored{ 0 }, driveTimeDiffers{ 0 }, settersBeside{ 0 };
			std::atomic<std::uint64_t> drainEntries{ 0 };
			// Lane steps' game time against what the steps advanced (decoupled), in microseconds, and the lane steps whose cap was raised.
			std::atomic<std::uint64_t> laneUs{ 0 }, advanceUs{ 0 }, capRaised{ 0 };
			// Steps in the tail, their start's wait for a player phase to end, and the main thread's waits for them.
			std::atomic<std::uint64_t> tailSteps{ 0 }, gateWaits{ 0 }, gateNs{ 0 }, gateMaxNs{ 0 }, gateAtJoin{ 0 }, gateIdle{ 0 };
			std::atomic<std::uint64_t> fronts{ 0 }, frontWaits{ 0 }, frontWaitNs{ 0 }, frontWaitMaxNs{ 0 };
			std::atomic<std::uint64_t> ticks{ 0 }, tickWaits{ 0 }, stepStartWaits{ 0 }, stepStartNs{ 0 }, stepStartMaxNs{ 0 }, tickWaitNs{ 0 }, tickWaitMaxNs{ 0 }, quietMisses{ 0 }, mainLocksBeside{ 0 }, mainLockBesideNs{ 0 };
		};
		extern Stats g_stats;

		// After a mark, a segment counts for this long, then stops until the next mark (crowd-anim's segments place NPCs 12 s in).
		constexpr double kSegmentSeconds = 10.0;
		extern std::atomic<bool> g_counting;
		extern std::string g_segment;
		extern bool g_segmentTimed;
		extern bool g_segmentDumped;
		extern std::chrono::steady_clock::time_point g_segmentStart;
		extern double g_segmentSeconds;
		bool Counting() noexcept;

		extern std::atomic<std::uint64_t> g_lastStepNs;
		extern std::uint64_t g_releaseNs;
		extern bool g_firstPending;
		void FirstMainLock(std::uint64_t a_at, std::uintptr_t a_caller, Class a_class);

		struct Entry
		{
			RE::bhkRigidBody* body = nullptr;
			float position[4]{};
			float rotation[4]{};
			float stepTime = 0.0f;  // the step time the call would have read
		};
		extern std::mutex g_setLock;
		extern std::vector<Entry> g_set;
		extern std::unordered_map<RE::bhkRigidBody*, std::uint32_t> g_setIndex;

		/** @brief The lane step's time inputs, put back at its step's start. */
		struct StepTime
		{
			std::atomic<bool> valid{ false };
			float frameDelta = 0.0f, stepSize = 0.0f;
		};
		extern StepTime g_time;
		extern std::atomic<float> g_laneFrameDelta;

		RE::hkpWorld* WorldOf(RE::bhkRigidBody* a_body);
		float StepTimeNow();
		bool Record(RE::bhkRigidBody* a_body, const float* a_position, const float* a_rotation);
		void RestoreStepTime();

		void AcquireStep() noexcept;
		void EndStepHold() noexcept;

		struct Watch
		{
			bool on = false;
			std::atomic<bool> arming{ false };
			std::atomic<std::uint64_t> threads{ 0 }, arms{ 0 };
			std::chrono::steady_clock::time_point next{};
			std::array<std::uintptr_t, 4> addresses{};
		};
		extern Watch g_watch;
		LONG CALLBACK OnWatchTrap(EXCEPTION_POINTERS* a_info);
		void MaybeArmWatch();

		void Dump(std::string_view a_why);
		bool LogBodies(const std::string& a_label, std::string& a_error);

		void AtTickFront();
		void AtTickEnd();
		void AtLaneRelease();
	}
}
