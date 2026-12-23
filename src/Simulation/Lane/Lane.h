#pragma once

#include <cstdint>
#include <string>

/**
* @brief The simulation lane.
*
* Main::Update is split in two. The main iteration runs on every pass: the input poll, the player's update, movement and
* animation, the camera, the cull, CS's capture and publish, the UI pump, and the player's 3D update after the capture. The lane
* step runs only on lane passes, at a fixed rate (a CS setting, 60 Hz by default): the serving thread's job lists for the NPCs
* and the world (AI, movement, animation, ragdolls, Havok, the world pass, Papyrus, the task pool and SKSE tasks), and
* Main::Update's own NPC and world calls (projectiles, effects, the process lists, the grid). The lane step's frame delta is the
* time since the last lane step. The sync point is the frame-job wait's return on a lane pass.
*
* The user can play without it (Simulation/Step.h). Then none of this is installed, and the questions below answer no.
*/
namespace Simulation::Lane
{
	inline constexpr std::uint32_t kRateMin = 20;
	inline constexpr std::uint32_t kRateMax = 240;
	inline constexpr std::uint32_t kRateDefault = 60;

	/** @brief The lane's rate in steps a second. Any thread; applied at the next pass. */
	std::uint32_t GetRate() noexcept;
	void SetRate(std::uint32_t a_rate) noexcept;

	/** @brief Main thread: this pass runs no lane step (no frame jobs). */
	bool MainOnlyPass() noexcept;

	/** @brief Main thread: the engine chose an unpaused pass, and its frame-job wait has not returned. */
	bool InPass() noexcept;

	/**
	* @brief Main thread: no frame job polls input in this pass, so the main thread does (a main-only pass, or a lane pass whose step
	* overlaps the passes after it: its Poll controls job is skipped).
	*/
	bool MainPollsInput() noexcept;

	/**
	* @brief The overlapped lane: lists 5-7 of the last lane step still run beside the main thread. They are joined at the next
	* lane pass, or earlier when a pass needs the engine to itself. Any thread.
	*/
	bool TailOutstanding() noexcept;

	/**
	* @brief Main thread: an overlapped lane step has begun and its sync point has not run. What its writers have written so far is
	* that step's, and the publication's newest seal is the step before it.
	*/
	bool StepUnsealed() noexcept;

	/**
	* @brief How many tails have been joined. A reader that a running tail may still use stays alive until this moves past the
	* value seen while TailOutstanding() held. Any thread.
	*/
	std::uint64_t TailJoins() noexcept;

	/** @brief Main thread: joins the last lane step's tail now, if it runs (engine code about to run: a test command). No-op elsewhere. */
	void JoinTail();

	/**
	* @brief The Havok step proper of a tail step begins or ends, on its thread. The Cell animations job's
	* writer span lets the read window open while the step runs, since the step writes only Havok state, which CS's capture does not
	* read live; it takes the span back at the step's end.
	*/
	void StepProperBegins() noexcept;
	void StepProperEnds() noexcept;

	/**
	* @brief A tail thread of an overlapped step: a_call(a_arg) runs at the join on the main thread instead, right
	* after the player's Ragdoll post physics, with the lane step's time and as a job thread would run it. One slot; a later call
	* replaces an earlier one that has not run. False on any other thread or step: the caller runs the work itself.
	*/
	bool DeferAfterRagdolls(void (*a_call)(void*), void* a_arg) noexcept;

	/**
	* @brief Main thread, at the snapshot's capture: HDT-SMP's read window (from the temp effects call) ends. A no-op while none is open.
	*/
	void CaptureBegins();

	/**
	* @brief At install: a_callback runs on a tail writer's thread when its outermost writer span ends (the actor world pass job,
	* Particles, Animated cell object update), after the span released the read window. For readers of what the writer
	* wrote (the simulation publication), which need not hold the window.
	*/
	void SetAfterWriter(void (*a_callback)());

	/** @brief Whether this thread is inside a tail writer's span (SetAfterWriter runs at its end). */
	bool InWriter() noexcept;

	/**
	* @brief Main thread, in guest and d3d11, right before the swap chain's present, which blocks for the GPU or the display: releases
	* the frame jobs that wait for the present (stage event 9: list 7 and list 6's end), so they run during that wait instead of after
	* it, where the main thread would wait for them at the frame-job wait. Only in a pass whose frame jobs run.
	*/
	void BeforePresent();

	/** @brief At plugin load, from Simulation::Install: the call-site hooks. Fatal when one can't go in. */
	void Install();

	/** @brief At kDataLoaded: the shader timers' callback. */
	void OnDataLoaded();

	/** @brief The rate, this pass and the counters as JSON, for a diagnostic capture. Main thread. */
	std::string DescribeState();

	/** @brief The counters, as a log line. Any thread. */
	std::string StatsLine();
}
