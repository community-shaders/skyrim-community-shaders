#pragma once

#include <cstdint>
#include <string>

/**
* @brief The simulation lane (read-window-elimination.md 3.3, B5; rw-b5.md).
*
* Main::Update is split in two. The main iteration runs on every pass: the input poll, the player's update, movement and
* animation, the camera, the cull, CS's capture and publish, the UI pump, and the player's 3D update after the capture. The lane
* step runs only on lane passes, at a fixed rate (a CS setting, 60 Hz by default): the serving thread's job lists for the NPCs
* and the world (AI, movement, animation, ragdolls, Havok, the world pass, Papyrus, the task pool and SKSE tasks), and
* Main::Update's own NPC and world calls (projectiles, effects, the process lists, the grid). The lane step's frame delta is the
* time since the last lane step. The sync point is the frame-job wait's return on a lane pass.
*
* Lockstep (the user's opt-out) runs the lane step on every pass, which is the engine's own behaviour: every hook passes through.
*
* Plugins: at every sync point CS sends the SKSE message kSimulationStepPublished (sender "CommunityShaders") with a
* SimulationStepPublished. It is sent on the main thread, after the lane step's jobs, task pool and SKSE tasks ran.
*/
namespace Simulation::Lane
{
	/** @brief The SKSE message type of "simulation step published". */
	inline constexpr std::uint32_t kSimulationStepPublished = 0x43534C31;  // 'CSL1'

	/** @brief The message's data. Version 1. */
	struct SimulationStepPublished
	{
		std::uint32_t version = 1;
		std::uint32_t decoupled = 0;  // 1 when the lane runs at its own rate, 0 in lockstep
		std::uint64_t step = 0;       // lane steps so far, this one included
		float seconds = 0.0f;         // the step's game seconds (the frame delta the lane's jobs saw)
		float realSeconds = 0.0f;     // the step's real seconds
	};

	enum class Mode : std::uint32_t
	{
		Decoupled = 0,
		Lockstep = 1
	};

	inline constexpr std::uint32_t kRateMin = 20;
	inline constexpr std::uint32_t kRateMax = 240;
	inline constexpr std::uint32_t kRateDefault = 60;

	/** @brief The mode setting. Any thread; applied at the next pass. */
	Mode GetMode() noexcept;
	void SetMode(Mode a_mode) noexcept;

	/** @brief The lane's rate in steps a second. Any thread; applied at the next pass. */
	std::uint32_t GetRate() noexcept;
	void SetRate(std::uint32_t a_rate) noexcept;

	/** @brief Whether decoupling can run on this runtime (AE 1.6.1170 or SE 1.5.97, hooks installed). */
	bool Available() noexcept;

	/**
	* @brief The game seconds of this pass's main iteration: the engine's frame delta in lockstep, the main iteration's own on a lane
	* pass (whose global delta holds the lane step's). For CS's readers of the frame delta. Any thread.
	*/
	float FrameSeconds() noexcept;

	/** @brief Main thread: this pass is decoupled and runs no lane step (no frame jobs). */
	bool MainOnlyPass() noexcept;

	/**
	* @brief Main thread: no frame job polls input in this pass, so the main thread does (a main-only pass, or a lane pass whose step
	* overlaps the passes after it: its Poll controls job is skipped).
	*/
	bool MainPollsInput() noexcept;

	/**
	* @brief The texture transforms' step: it steps when the engine's TexcoordOffset buffer flips to a lane step's values, once a lane
	* step when decoupled, at every call otherwise. A reader of every material's TexcoordOffset may keep its values while it
	* holds. Main thread.
	*/
	std::uint64_t TextureStep() noexcept;

	/**
	* @brief How many times the TexcoordOffset buffer has flipped, in every mode. The controllers that write a buffer run between two
	* flips and stamp their texcoord records with this count; a reader that captured the index with a count takes the newest record
	* stamped at or before it. Any thread.
	*/
	std::uint64_t TextureFlips() noexcept;

	/**
	* @brief The overlapped lane: lists 5-7 of the last lane step still run beside the main thread. They are joined at the next
	* lane pass, or earlier when a pass needs the engine to itself. Any thread.
	*/
	bool TailOutstanding() noexcept;

	/**
	* @brief How many tails have been joined. A reader that a running tail may still use stays alive until this moves past the
	* value seen while TailOutstanding() held. Any thread.
	*/
	std::uint64_t TailJoins() noexcept;

	/** @brief Main thread: joins the last lane step's tail now, if it runs (engine code about to run: a test command). No-op elsewhere. */
	void JoinTail();

	/**
	* @brief The Havok step proper of a tail step (async) begins or ends, on its thread. The Cell animations job's
	* writer span lets the read window open while the step runs, since the step writes only Havok state, which CS's capture does not
	* read live (havokasync.md); it takes the span back at the step's end.
	*/
	void StepProperBegins() noexcept;
	void StepProperEnds() noexcept;

	/**
	* @brief A tail thread of an async step: a_call(a_arg) runs at the join on the main thread instead, right
	* after the player's Ragdoll post physics, with the lane step's time and as a job thread would run it. One slot; a later call
	* replaces an earlier one that has not run. False on any other thread or step: the caller runs the work itself.
	*/
	bool DeferAfterRagdolls(void (*a_call)(void*), void* a_arg) noexcept;

	/**
	* @brief Main thread, at the snapshot's capture: runs the before-capture callback (SetBeforeCapture), then HDT-SMP's read window
	* (from the temp effects call) ends. The window part is a no-op while none is open.
	*/
	void CaptureBegins();

	/**
	* @brief At install: a_callback runs on the main thread at the capture, before HDT-SMP's read window closes, in every mode. HDT-SMP's
	* bone writes are done there and the tail's writers still wait, so it may read what HDT-SMP wrote. One slot.
	*/
	void SetBeforeCapture(void (*a_callback)());

	/**
	* @brief At install: a_callback runs on a tail writer's thread when its outermost writer span ends (the actor world pass job,
	* Particles, Animated cell object update), after the span released the read window, in every mode. For readers of what the writer
	* wrote (the simulation publication), which need not hold the window.
	*/
	void SetAfterWriter(void (*a_callback)());

	/** @brief Whether this thread is inside a tail writer's span (SetAfterWriter runs at its end). */
	bool InWriter() noexcept;

	/**
	* @brief Any thread: a node's world pass ran (the writer publish observe mode's hooks). Counted when it runs on a thread other than the
	* main one while a read window holds the tail's writers: the overlapped lane's race-1 watch.
	*/
	void NoteSceneWrite(bool a_npcRoot, std::uintptr_t a_caller) noexcept;

	/**
	* @brief The NPC generation, for captures that keep what they read of NPCs. Decoupled, it steps once a lane step, at the
	* sync point: NPCs change only in the lane step, so a capture may reuse its NPC rows while the value holds. The player and the
	* camera are not covered: they change every pass. In lockstep, or without the lane, it steps at every call, so nothing is kept.
	* Main thread.
	*/
	std::uint64_t NpcGeneration() noexcept;

	/**
	* @brief Main thread, in guest and d3d11, right before the swap chain's present, which blocks for the GPU or the display: releases
	* the frame jobs that wait for the present (stage event 9: list 7 and list 6's end), so they run during that wait instead of after
	* it, where the main thread would wait for them at the frame-job wait. Only in a pass whose frame jobs run.
	*/
	void BeforePresent();

	/** @brief At plugin load, after Scheduling::EngineJobs::Install: the call-site hooks (they pass through in lockstep). */
	void Install();

	/** @brief At kDataLoaded: the shader timers' callback. */
	void OnDataLoaded();

	/** @brief The counters, as a log line. Any thread. */
	std::string StatsLine();
}
