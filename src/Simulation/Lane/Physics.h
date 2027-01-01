#pragma once

/**
 * @brief The Havok world split.
 *
 * - The input set: keyframed-body drives from any thread but the stepping one are kept and applied at the next step's start, so each uses the step time of
 * the step that integrates it.
 * - The tail's step: in an overlapped lane step the Havok step heads the tail (Simulation::Lane) and starts once the next main pass's player phase has
 * ended, or right after the tick when the next pass steps the lane. Without it (few CPUs, or Precision without its compat hooks) each lane step runs
 * whole inside its pass.
 *
 * Contact results written on the step's thread (the player's water state, collision damage and trap hits, telekinesis contacts) reach game code at the
 * join, up to one lane period later than without the lane.
 */
namespace Simulation::Physics
{
	/** @brief Decided at kDataLoaded: there are enough CPUs, and Precision is not loaded or its compat hooks are in. Any thread. */
	bool TailStepAllowed() noexcept;

	/**
	 * @brief Main thread, for its work with the Havok world. Waits for a step that runs on another thread, and none starts until the hold ends, unless a
	 * join waits. Holds may nest.
	 */
	class WorldHold
	{
	public:
		WorldHold() noexcept;
		~WorldHold();
		WorldHold(const WorldHold&) = delete;
		WorldHold& operator=(const WorldHold&) = delete;
	};

	/** @brief Main thread, at the end of a pass's player phase and inside its hold: the tail's step may start once the hold ends. */
	void PlayerPhaseEnds() noexcept;

	/**
	 * @brief Main thread, at a tick's end: the next pass steps the lane, so it joins the tail before its own player phase. A step held for that phase
	 * would run inside the join, and the tail beside nothing.
	 */
	void LanePassNext() noexcept;

	/** @brief Main thread, around a join's wait. The tail's step may then start at once. */
	void JoinBegin() noexcept;

	void JoinEnd() noexcept;

	/** @brief A count of the player phases that ended, for WaitStepDue. Any thread. */
	std::uint32_t PlayerPhases() noexcept;

	/**
	 * @brief The Cell animations job's thread: waits until the step may start. a_phases is PlayerPhases() from before the lane pass was let go, so a phase
	 * that ended since counts.
	 */
	void WaitStepDue(std::uint32_t a_phases) noexcept;

	/** @brief Main thread, in the lane's join: the collision damage drain the tail's step held back. */
	void AtJoin();

	/** @brief Main thread: it sleeps in the update-rate cap until IdleEnd, so a tail step held for a player phase may start. */
	void IdleBegin() noexcept;
	void IdleEnd() noexcept;

	/** @brief At plugin load, before Simulation::Lane::Install. Fatal when a hook cannot be installed. */
	void Install();

	void OnDataLoaded();

	/**
	 * @brief Main thread, right after a lane step's bhkWorld::SetFrameDelta call: gives the step its whole time. Havok takes at most
	 * uMaxNumPhysicsStepsPerUpdate psi steps no longer than the step size, which SSE Display Tweaks sets from the main passes' frame time. The rest of a
	 * lane step's time would go to the carry, which the main-only passes' SetFrameDelta calls spend, and physics would run 20-25% slow. So its psi steps
	 * get longer, up to 1/30 s. With the engine's 3 steps that is enough for every lane rate. A lane rate that an ini value of 1 is too low for is logged.
	 */
	void KeepLaneStepTime() noexcept;
}
