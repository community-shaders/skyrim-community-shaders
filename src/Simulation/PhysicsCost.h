#pragma once

#include <string_view>

/**
* @brief The Havok step's cost and the plugin lease (havok-design.md, phase 4, stage S3; docs/development/plans/havokcost.md).
*
* Every piece has its own switch and is off by default:
* - CS_HAVOK_THREADS=N (1-8): the world steps multithreaded (simType 3) on N threads, the stepping thread and N-1 helpers.
*   CS_HAVOK_POOL picks the helpers: cs (default) runs them as host jobs on CS's scheduler, which have Havok's thread memory;
*   engine uses Havok's own hkCpuJobThreadPool with N-1 threads (iNumThreads:HAVOK). Multithreaded Havok changes the solver's
*   ordering, so stacks and ragdolls can settle differently (user call U-H4).
* - CS_HAVOK_RAGDOLL_FANOUT=1: the Ragdoll animation job's per-actor loop (SE 40360 / AE 41373) runs one actor at a time on
*   several host threads.
* - CS_HAVOK_LEASE (on by default, off turns it off): with CS_HAVOK_SPLIT=async and Improved Camera loaded, the main tick and
*   HUDMenu::PostDisplay wait while a step runs, so its collision bumper never swaps the player's shape beside a step (U-H2).
* - CS_HAVOK_TIMING=1: only the timings, for baselines.
* The timings (step, its psi steps, the ragdoll loop) go to the log with Physics' segment tables.
*/
namespace Simulation::PhysicsCost
{
	/** @brief Whether any piece here is on, so Physics installs its step timing. Any thread. */
	bool TimingWanted() noexcept;

	/** @brief At plugin load, from Physics::Install: the multithreaded step's and the ragdoll loop's hooks, and the lease's tick wait. */
	void Install();

	/** @brief At kDataLoaded, from Physics::OnDataLoaded: the simulation type and thread count, and the lease's PostDisplay wrap. */
	void OnDataLoaded();

	/** @brief Main thread: logs this segment's counters (Physics' Dump). */
	void Report(std::string_view a_segment);

	/** @brief Main thread: zeroes the counters at a test mark. */
	void Reset();
}
