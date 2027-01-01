#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

/** @brief The present and game update intervals and the threads' CPU times, for the performance overlay. */
namespace FrameTiming
{
	/** @brief The threads whose CPU time the overlay shows. */
	enum class Thread : std::uint8_t
	{
		Main,
		Render,  // the thread that runs the Present hook: the native render thread, else the main thread
		Submit,  // the submission thread
		Count
	};

	/** @brief The calling thread has this role now. Cheap when it already had. */
	void RegisterThread(Thread a_thread);

	bool SameThread(Thread a_a, Thread a_b);

	/** @brief The thread that handed a frame to the swap chain, right after the call returned. One producer at a time. */
	void OnPresented();

	/** @brief Whether any present was stamped this session. */
	bool Stamping();

	/** @brief The render thread's wait for the GPU or the display (frame pacing, a blocking present), in ms. Render thread. */
	void AddWaitMs(double a_ms);

	/** @brief Every wait added so far, in ms. Render thread. */
	double TotalWaitMs();

	/** @brief Main thread, once a pass of the main loop: a game update. a_laneStep: the pass ran a simulation step. */
	void OnMainPass(bool a_laneStep);

	/**
	 * @brief Writes the present intervals since the last call, in ms, oldest first, and returns their count. When a_out is too small, the
	 * oldest are dropped. One reader: the overlay's metrics, on the render thread.
	 */
	std::size_t TakePresentIntervals(std::span<float> a_out);

	/** @brief The same for the game update intervals (main-loop passes). */
	std::size_t TakeUpdateIntervals(std::span<float> a_out);

	/** @brief A thread's CPU time so far in ms, from its cycle counter. 0 before the thread registered. Any thread. */
	double ThreadCpuMs(Thread a_thread);

	/** @brief Totals so far. */
	struct PassCounts
	{
		std::uint64_t passes = 0;
		std::uint64_t laneSteps = 0;
	};
	PassCounts Passes();
}
