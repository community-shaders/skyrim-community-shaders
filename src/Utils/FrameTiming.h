#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

/**
 * @brief Frame timing at the points that define it, for the performance overlay.
 *
 * The present interval is stamped where a frame is handed to the swap chain: native mode's present on the submission thread, the
 * Present hook's call elsewhere. The game update interval is stamped at each main-loop pass. The CPU time of the main, render and submission threads comes from their cycle counters. Main-loop
 * passes and lane steps are counted where the lane runs them, so the overlay can set them beside the rendered frames.
 */
namespace FrameTiming
{
	/** @brief The threads whose CPU time the overlay shows. */
	enum class Thread : std::uint8_t
	{
		Main,
		Render,  // the thread that runs the Present hook: the native render thread, else the main thread
		Submit,  // native mode's submission thread
		Count
	};

	/** @brief Remembers the calling thread as a_thread. Cheap when it is already the one remembered. */
	void RegisterThread(Thread a_thread);

	/** @brief The role's system thread id, 0 before the thread registered. Any thread. */
	std::uint32_t ThreadId(Thread a_thread);

	/** @brief Whether two roles are the same thread (d3d11 and guest render on the main thread). */
	bool SameThread(Thread a_a, Thread a_b);

	/** @brief The thread that handed a frame to the swap chain, right after the call returned. One producer at a time. */
	void OnPresented();

	/** @brief Whether any present was stamped this session. */
	bool Stamping();

	/** @brief The render thread's wait for the GPU or the display (frame pacing, a blocking present), in ms. Render thread. */
	void AddWaitMs(double a_ms);

	/** @brief The waits added since the last call. Render thread. */
	double TakeWaitMs();

	/** @brief Every wait added so far, in ms. Render thread. */
	double TotalWaitMs();

	/** @brief Main thread, once a pass of the main loop: a game update. a_laneStep: the pass ran a simulation step. */
	void OnMainPass(bool a_laneStep);

	/**
	 * @brief The present intervals since the last call, in ms, oldest first. One reader: the overlay's metrics, on the render thread.
	 * @param a_out Receives up to its size; older ones of a longer burst are dropped.
	 * @return The count written.
	 */
	std::size_t TakePresentIntervals(std::span<float> a_out);

	/**
	 * @brief The game update intervals (main-loop passes) since the last call, in ms, oldest first. One reader: the overlay's metrics, on
	 * the render thread.
	 * @param a_out Receives up to its size; older ones of a longer burst are dropped.
	 * @return The count written.
	 */
	std::size_t TakeUpdateIntervals(std::span<float> a_out);

	/** @brief A thread's CPU time so far in ms, from its cycle counter. 0 before the thread registered. Any thread. */
	double ThreadCpuMs(Thread a_thread);

	/** @brief Main-loop passes and lane steps so far. */
	struct PassCounts
	{
		std::uint64_t passes = 0;
		std::uint64_t laneSteps = 0;
	};
	PassCounts Passes();
}
