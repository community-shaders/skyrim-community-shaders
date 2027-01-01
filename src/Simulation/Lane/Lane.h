#pragma once

#include <cstdint>
#include <string>

/**
 * @brief The simulation lane splits Main::Update in two.
 *
 * The main iteration runs on every pass: the input poll, the player's update, movement, animation and 3D, the camera, the cull, CS's capture and publish,
 * the UI pump. The lane step runs at a fixed rate: the serving thread's job lists for the NPCs and the world, and Main::Update's own NPC and world calls
 * (projectiles, effects, the process lists, the grid). Its frame delta is the time since the last lane step.
 *
 * The user can play without it (Simulation/Step.h). Then none of this is installed, and the questions below answer no.
 */
namespace Simulation::Lane
{
	inline constexpr std::uint32_t kRateMin = 20;
	inline constexpr std::uint32_t kRateMax = 240;
	inline constexpr std::uint32_t kRateDefault = 60;

	/** @brief Steps a second. Any thread. A change applies at the next pass. */
	std::uint32_t GetRate() noexcept;
	void SetRate(std::uint32_t a_rate) noexcept;

	bool MainOnlyPass() noexcept;

	/**
	 * @brief Main thread, after a tick's UpdateTimeManager, which has set the next pass's delta: whether that pass steps the lane, and so joins the tail
	 * first.
	 */
	bool NextPassStepsLane() noexcept;

	/** @brief Main thread: the engine chose an unpaused pass, and its frame-job wait has not returned. */
	bool InPass() noexcept;

	/** @brief Main thread: no frame job polls input in this pass, so the main thread does. */
	bool MainPollsInput() noexcept;

	/**
	 * @brief The end of the last lane step still runs beside the main thread, until the next lane pass or a pass that needs the engine to itself. Any
	 * thread.
	 */
	bool TailOutstanding() noexcept;

	/** @brief Main thread: an overlapped lane step has begun and its sync point has not run, so the newest seal is of the step before it. */
	bool StepUnsealed() noexcept;

	/** @brief A reader that a running tail may still use stays alive until this moves past the value seen while TailOutstanding() held. Any thread. */
	std::uint64_t TailJoins() noexcept;

	/** @brief No-op off the main thread. */
	void JoinTail();

	/**
	 * @brief The stepping thread of a tail step. The Cell animations job's writer span lets the read window open between the two, since the step writes
	 * only Havok state, which CS's capture does not read live.
	 */
	void StepProperBegins() noexcept;
	void StepProperEnds() noexcept;

	/**
	 * @brief On a tail thread of an overlapped step: a_call(a_arg) runs at the join instead, on the main thread, right after the player's Ragdoll post
	 * physics. One slot: a later call replaces one that has not run. False elsewhere.
	 */
	bool DeferAfterRagdolls(void (*a_call)(void*), void* a_arg) noexcept;

	/** @brief Main thread, at the snapshot's capture: ends an open read window. */
	void CaptureBegins();

	/** @brief At install: a_callback runs on a tail writer's thread at the end of its outermost writer span, for readers of what it wrote. */
	void SetAfterWriter(void (*a_callback)());

	bool InWriter() noexcept;

	/** @brief At plugin load. Fatal when a hook can't go in. */
	void Install();

	void OnDataLoaded();

	std::string DescribeState();
}
