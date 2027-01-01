// The Havok world split: its state, the input set, the world word that orders the tail's step against the main thread, and the public API.

#include "Simulation/Lane/Physics.h"
#include "Simulation/Lane/PhysicsInternal.h"

#include "Simulation/Lane/Lane.h"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <vector>

namespace Simulation::Physics
{
	using namespace detail;

	namespace detail
	{
		bool g_installed = false;
		std::atomic<bool> g_tailStep{ false };

		// The Havok step's time globals: what the next step advances (bhkWorld::SetFrameDelta's delta up to the cap), the psi-step size, the time over the
		// cap and uMaxNumPhysicsStepsPerUpdate:HAVOK's value.
		float* g_stepTime = nullptr;                // SE 512261 / AE 389089
		float* g_stepSize = nullptr;                // SE 512263 / AE 389091
		float* g_carry = nullptr;                   // SE 525047 / AE 411517
		const std::uint32_t* g_maxSteps = nullptr;  // SE 512291 / AE 389139

		thread_local bool t_inStep = false;  // this thread runs the step (its outermost call)

		std::mutex g_setLock;
		std::vector<Entry> g_set;
		std::unordered_map<RE::bhkRigidBody*, std::uint32_t> g_setIndex;

		RE::hkpWorld* WorldOf(RE::bhkRigidBody* a_body)
		{
			auto* hk = a_body ? static_cast<RE::hkpWorldObject*>(a_body->referencedObject.get()) : nullptr;
			return hk ? hk->world : nullptr;
		}

		bool Record(RE::bhkRigidBody* a_body, const float* a_position, const float* a_rotation)
		{
			if (!WorldOf(a_body))
				return false;
			Entry entry{ .body = a_body };
			std::copy_n(a_position, 3, entry.position);
			std::copy_n(a_rotation, 4, entry.rotation);
			std::scoped_lock lock(g_setLock);
			if (const auto it = g_setIndex.find(a_body); it != g_setIndex.end()) {
				// The last drive wins, since a drive sets velocities from the body's current place, which only a step moves.
				g_set[it->second] = entry;
				return true;
			}
			a_body->IncRefCount();
			g_setIndex.emplace(a_body, static_cast<std::uint32_t>(g_set.size()));
			g_set.push_back(entry);
			return true;
		}
	}

	namespace
	{
		// Who uses the world: the main thread (kMain, a WorldHold) or a step on another thread (kStep). They exclude each other, but a waiting join
		// (kJoining) lets the step go first.
		// The Cell animations job also holds the tail's step until the next player phase has ended, a join waits or the main thread idles (kIdle), so the
		// step runs beside the middle of a main pass (cull, capture), which does not use the world. The next pass has no such phase to wait for when it
		// steps the lane, since it joins first (kLaneNext). The bits above count the player phases that ended.
		constexpr std::uint32_t kMain = 1, kStep = 2, kJoining = 4, kIdle = 8, kLaneNext = 16, kPhaseEnd = 32;
		std::atomic<std::uint32_t> g_world{ 0 };
		std::uint32_t g_holds = 0;  // main thread: its nested holds

		/** @brief Waits for the word to change from a_seen. Every change a waiter can wait for wakes the word. */
		std::uint32_t NextWorld(std::uint32_t a_seen) noexcept
		{
			::WaitOnAddress(&g_world, &a_seen, sizeof(a_seen), INFINITE);
			return g_world.load(std::memory_order_acquire);
		}

		/** @brief Whether the main thread's use of the world holds a step back. */
		bool HeldByMain(std::uint32_t a_word) noexcept { return (a_word & (kMain | kJoining)) == kMain; }

		void SetWorld(std::uint32_t a_bit) noexcept
		{
			g_world.fetch_or(a_bit, std::memory_order_acq_rel);
			::WakeByAddressAll(&g_world);
		}

		void ClearWorld(std::uint32_t a_bit) noexcept
		{
			g_world.fetch_and(~a_bit, std::memory_order_acq_rel);
			::WakeByAddressAll(&g_world);
		}
	}

	namespace detail
	{
		/** @brief A stepping thread other than the main thread: waits until the step may use the world. */
		void AcquireStep() noexcept
		{
			for (auto s = g_world.load(std::memory_order_acquire);;) {
				if (HeldByMain(s))
					s = NextWorld(s);
				else if (g_world.compare_exchange_weak(s, s | kStep, std::memory_order_acq_rel, std::memory_order_acquire))
					return;
			}
		}

		void ReleaseStep() noexcept { ClearWorld(kStep); }
	}

	WorldHold::WorldHold() noexcept
	{
		if (g_holds++ != 0)
			return;
		for (auto s = g_world.load(std::memory_order_acquire);;) {
			if (s & kStep) {
				s = NextWorld(s);
			} else if (g_world.compare_exchange_weak(s, s | kMain, std::memory_order_acq_rel, std::memory_order_acquire)) {
				return;
			}
		}
	}

	WorldHold::~WorldHold()
	{
		if (--g_holds == 0)
			ClearWorld(kMain);
	}

	void PlayerPhaseEnds() noexcept
	{
		// The tail that kLaneNext let go was joined before this phase. The next one is not queued yet.
		g_world.fetch_and(~kLaneNext, std::memory_order_acq_rel);
		g_world.fetch_add(kPhaseEnd, std::memory_order_acq_rel);
	}

	void LanePassNext() noexcept { SetWorld(kLaneNext); }

	void JoinBegin() noexcept { SetWorld(kJoining); }
	void JoinEnd() noexcept { ClearWorld(kJoining); }

	void IdleBegin() noexcept { SetWorld(kIdle); }
	void IdleEnd() noexcept { ClearWorld(kIdle); }

	std::uint32_t PlayerPhases() noexcept { return g_world.load(std::memory_order_acquire) / kPhaseEnd; }

	void WaitStepDue(std::uint32_t a_phases) noexcept
	{
		auto s = g_world.load(std::memory_order_acquire);
		while (HeldByMain(s) || (!(s & (kJoining | kIdle | kLaneNext)) && s / kPhaseEnd == a_phases))
			s = NextWorld(s);
	}

	bool TailStepAllowed() noexcept { return g_tailStep.load(std::memory_order_relaxed); }

	void KeepLaneStepTime() noexcept
	{
		if (*g_carry <= 1e-6f || *g_maxSteps == 0)
			return;
		const float want = *g_stepTime + *g_carry;
		const float size = want / static_cast<float>(*g_maxSteps);
		constexpr float kLongestStep = 1.0f / 30.0f;
		if (size > kLongestStep) {
			// A single long pass loses time here as it does in the engine. A rate this low loses some in every lane step.
			static std::uint32_t s_loggedRate = 0;
			const auto rate = Lane::GetRate();
			if (1.0f / static_cast<float>(rate) >= kLongestStep * static_cast<float>(*g_maxSteps) && std::exchange(s_loggedRate, rate) != rate)
				logger::warn(
					"[Physics] physics run slower than the game: at an NPC Simulation Rate of {} Hz a step needs {:.0f} ms of physics, and uMaxNumPhysicsStepsPerUpdate={} "
					"in the [HAVOK] section of Skyrim.ini allows {:.0f} ms. Set the ini value to its default of 3, or the rate above 30 Hz",
					rate, 1000.0f / static_cast<float>(rate), *g_maxSteps, 1000.0f * kLongestStep * static_cast<float>(*g_maxSteps));
			return;
		}
		*g_stepSize = (std::max)(*g_stepSize, size);
		*g_stepTime = want;
		*g_carry = 0.0f;
	}
}
