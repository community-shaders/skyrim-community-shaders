#pragma once

#include <functional>
#include <string_view>

/**
* @brief A main-thread point once per frame, after JobListManager's frame-job wait in Main::Update (SE 34554, AE 35409).
* When it returns the frame's jobs are done and the engine is back to one thread.
* SKSE's AddTask runs on job threads in this setup, so use this when code must run on the main thread.
*/
namespace RenderGraph::Engine::MainTick
{
	/**
	* @brief Runs a_callback on the main thread after every frame-job wait, in the order added. Main thread, at plugin load.
	* A callback must not call Add. False, logged, when the hook could not be installed.
	*/
	bool Add(std::string_view a_name, std::function<void()> a_callback);

	/** @brief Add, but a_callback runs before every callback added with Add. AddFirst callbacks run in the order added. */
	bool AddFirst(std::string_view a_name, std::function<void()> a_callback);

	/**
	* @brief AddFirst, but a_callback runs before every other callback, AddFirst ones included. For the update's copy group join: in an
	* update without frame jobs (the simulation lane's main-only pass) the group can still read engine memory at the wait, and the
	* AddFirst callbacks write it (the player's 3D update, the sky and particle jobs). At most one front callback.
	*/
	bool AddFront(std::string_view a_name, std::function<void()> a_callback);

	/**
	* @brief Add, but a_callback is skipped at a tick where engine frame jobs still run beside the main thread (the simulation lane's
	* overlapped tail): it runs at the next tick without them. For callbacks that change engine state or let engine objects go.
	* When every tick has jobs beside it (every pass steps the lane), the tick ends them once they are done, or waits for them after
	* the idle callbacks were skipped for kIdleStarvedMs.
	*/
	bool AddIdle(std::string_view a_name, std::function<void()> a_callback);

	/** @brief Replaces the frame-job wait when it returns true. Main thread. */
	using WaitHook = bool (*)();
	/** @brief Whether engine frame jobs still run beside the main thread. Main thread. */
	using BusyTest = bool (*)();
	/**
	* @brief Ends the engine frame jobs running beside the main thread, so the idle callbacks can run: at once when they are done, or
	* by waiting for them when a_wait. True when none run after it. Main thread.
	*/
	using IdleJoin = bool (*)(bool a_wait);

	/** @brief How long the idle callbacks may be skipped before the tick waits for the jobs beside it. */
	inline constexpr int kIdleStarvedMs = 100;

	/** @brief The simulation lane's hooks (Simulation/Lane.cpp). Main thread, at plugin load. */
	void SetWaitHook(WaitHook a_hook, BusyTest a_busy, IdleJoin a_join);

	/**
	* @brief Runs the idle callbacks now, in their order, and skips them at this update's tick. The simulation lane calls it at a lane
	* pass's start, after it joined the last step's tail and before the frame jobs start, where no engine job runs beside the main
	* thread. Otherwise every tick of a lane that steps each pass has a fresh tail beside it, and the idle callbacks would wait for one
	* every kIdleStarvedMs. Main thread.
	*/
	void RunIdle();

	/** @brief The engine's own frame-job wait, without the callbacks. Main thread. */
	void WaitForFrameJobsOriginal();
}
