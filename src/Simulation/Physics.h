#pragma once

#include <cstdint>
#include <string_view>

/**
* @brief The Havok world split (havok-design.md, phase 4), stages S0 and S1.
*
* CS_HAVOK_SPLIT picks the stage. Off (the default) installs nothing.
* - observe (S0): probes only. The step's length and its parts, the world lock's users by thread and caller, the waits a split
*   step would cause at main-only passes' fronts, contact callbacks by thread, keyframed-body and body-setter calls, and with
*   CS_HAVOK_WATCH=1 data breakpoints on a few bodies and the step time. Tables go to the log at each test mark and at exit.
* - queue (S1): keyframed-body drives (SE 76268 / AE 78100) from any thread but the stepping one go into an input set. The stepping
*   thread applies the set at the next step's start, so each drive uses the step time of the step that integrates it. A lane
*   step's time inputs are kept and put back at its step's start. The step stays where it is. CS_HAVOK_PROBES=1 adds S0's probes.
* - async (S2) is lead H2's work; until then it acts as queue.
*/
namespace Simulation::Physics
{
	enum class Split : std::uint32_t
	{
		Off,
		Observe,
		Queue,
		Async
	};

	/** @brief CS_HAVOK_SPLIT, read once. Any thread. */
	Split GetSplit() noexcept;

	/** @brief The input set is on (queue, and async until H2). Any thread. */
	bool QueueOn() noexcept;

	/** @brief A step runs on another thread than the calling one. False when nothing is installed. Any thread. */
	bool StepRunning() noexcept;

	/** @brief Inside a counted segment: the 10 s after a test mark, or from the start until the first mark. Any thread. */
	bool InSegment() noexcept;

	/**
	* @brief At plugin load, before Simulation::Lane::Install: the hooks of the chosen stage. With CS_HAVOK_SPLIT off, the step's
	* timings and segment tables only when Simulation::PhysicsCost wants them (PhysicsCost.h).
	*/
	void Install();

	/** @brief At kDataLoaded: the listener hooks and the test command. */
	void OnDataLoaded();

	/**
	 * @brief Main thread, right after a decoupled lane step's bhkWorld::SetFrameDelta call. Keeps the lane step's whole time in
	 * the Havok step against the psi-step cap (on unless CS_HAVOK_KEEP_STEP_TIME=0, whatever CS_HAVOK_SPLIT is), then records
	 * the step's time inputs for the input set.
	 */
	void OnLaneStepTime() noexcept;

	/** @brief Main thread, a test mark: logs the segment's tables and starts a new segment named a_label. */
	void Mark(std::string_view a_label);
}
