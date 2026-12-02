#pragma once

#include <cstdint>
#include <string_view>

/**
* @brief The Havok world split (havok-design.md, phase 4), stages S0 to S2.
*
* CS_HAVOK_SPLIT picks the stage; unset is async. Off installs nothing.
* - observe (S0): probes only. The step's length and its parts, the world lock's users by thread and caller, the waits a split
*   step would cause at main-only passes' fronts, contact callbacks by thread, keyframed-body and body-setter calls, and with
*   CS_HAVOK_WATCH=1 data breakpoints on a few bodies and the step time. Tables go to the log at each test mark and at exit.
* - queue (S1): keyframed-body drives (SE 76268 / AE 78100) from any thread but the stepping one go into an input set. The stepping
*   thread applies the set at the next step's start, so each drive uses the step time of the step that integrates it. A lane
*   step's time inputs are kept and put back at its step's start. The step stays where it is. CS_HAVOK_PROBES=1 adds S0's probes.
* - async (S2): queue, and in a decoupled overlapped lane step the Havok step leaves the lane pass's wait and heads the overlapped
*   tail (Simulation::Lane). The step starts once the next main pass's player phase has ended, the main thread sleeps in the
*   update-rate cap, or a join waits. The main thread's player phase and main tick never run beside the step proper: the step
*   waits for them, and they wait for it (counted). Off below 8 CPUs, outside native, in lockstep, and while a
*   Havok plugin that is not checked is loaded (U-H3, CS_HAVOK_ASYNC_BLOCK); then it acts as queue. See havokasync.md.
*   Contact results written on the step's thread (the player's water state and underwater camera, collision damage and trap
*   hits on the player, telekinesis contacts) reach game code at the join, up to one lane period (16.7 ms at 60 Hz) later than
*   in lockstep (U-H1, accepted).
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

	/** @brief The input set is on (queue and async). Any thread. */
	bool QueueOn() noexcept;

	/**
	* @brief CS_HAVOK_SPLIT=async may run the step in the tail: the switch is async and no unchecked Havok plugin is loaded. Decided at
	* kDataLoaded; false before. The lane adds its own conditions (an overlapped decoupled step). Any thread.
	*/
	bool AsyncOn() noexcept;

	/**
	* @brief Main thread, async: the player phase of a decoupled pass begins. Waits while the tail's step runs (a front wait); while
	* the phase runs no tail step starts.
	*/
	void FrontBegin() noexcept;

	/** @brief Main thread, async: the player phase ended. A tail step waiting for it may start. */
	void FrontEnd() noexcept;

	/** @brief Main thread, async: a join of the lane's tail waits for it. A tail step may start at once. */
	void JoinBegin() noexcept;

	/** @brief Main thread, async: the join ended. */
	void JoinEnd() noexcept;

	/**
	* @brief The Cell animations job's thread, async: waits until the step may start (the main thread's next player phase has ended,
	* or a join waits), then holds the main thread's player phase and tick off until the step ends or StepWindowClose.
	*/
	void StepWindowOpen() noexcept;

	/** @brief The Cell animations job's thread, async: the job ended; ends the step's hold if the step did not. */
	void StepWindowClose() noexcept;

	/** @brief Main thread, async, in the lane's join with the lane step's time: the collision damage drain the tail's step held back. */
	void AtJoin();

	/**
	* @brief Main thread, async: a short read of Havok state may run now (no tail step runs, and none starts until QuietEnd). False
	* while a step runs: the caller keeps what it read last.
	*/
	bool QuietBegin() noexcept;

	/** @brief Main thread: ends a QuietBegin that returned true. */
	void QuietEnd() noexcept;

	/**
	* @brief Main thread, async: a plugin's main-thread work that uses the Havok world begins (Compat/Precision.h). Waits while the
	* tail's step proper runs, and no step proper starts until PluginEnd. True if it holds the step off; a_waitedNs gets the wait.
	*/
	bool PluginBegin(std::uint64_t& a_waitedNs) noexcept;

	/** @brief Main thread: ends a PluginBegin that returned true. */
	void PluginEnd() noexcept;

	/** @brief Main thread, async: it sleeps (the update-rate cap's wait) until IdleEnd; a tail step held for a player phase may start. */
	void IdleBegin() noexcept;
	void IdleEnd() noexcept;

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
