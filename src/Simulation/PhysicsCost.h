#pragma once

#include <string_view>

/**
* @brief The Havok step's timing and the plugin lease (havok-design.md, stage S3; docs/development/plans/havokcost.md).
*
* - The lease: with Improved Camera loaded, the main tick and HUDMenu::PostDisplay wait while a step runs, so its collision bumper
*   never swaps the player's shape beside a step (U-H2).
* - CS_HAVOK_TIMING=1: the ragdoll loop's timings, for baselines. They go to the log with Physics' segment tables.
*/
namespace Simulation::PhysicsCost
{
	/** @brief At plugin load, from Physics::Install: the ragdoll loop's timing hook and the lease's tick wait. */
	void Install();

	/** @brief At kDataLoaded, from Physics::OnDataLoaded: the lease's PostDisplay wrap. */
	void OnDataLoaded();

	/** @brief Main thread: logs this segment's counters (Physics' Dump). */
	void Report(std::string_view a_segment);

	/** @brief Main thread: zeroes the counters at a test mark. */
	void Reset();
}
