#pragma once

#include <cstdint>

/**
 * @brief Native: driver memory frees run in the time the thread that presents would otherwise wait.
 *
 * BasicRHI queues every driver memory free (Device::SetDeferredFrees): Vulkan's vkFreeMemory, D3D12's last release of a heap or a
 * committed resource. On NVIDIA such a free takes a driver lock that command recording on every other thread needs, so a free on
 * the deleter thread stalled the render thread's recording for as long as it took. Here the render thread frees the queue itself,
 * in the waits before its next frame, inside a time budget a little under the wait it predicts: the wait for the previous present
 * while the submission thread is still in that present's own waits, the frame latency wait for the GPU, a frame limiter's sleep,
 * Reflex's sleep, and the deactivated game's 50 ms pace. A thread that presents without the render thread (menus, loading
 * screens) frees in a fixed budget after its present.
 *
 * Levels, chosen at each window from the queue's size and age and from memory pressure:
 * - Slack: the queue is small. The budget is the predicted wait less a margin, and the slice stops once the wait is over. A
 *   predicted wait under 0.5 ms gives no slack: Floor then.
 * - Floor: no slack. Only items estimated to fit kFloorMs (CS_FREE_SLICE_MIN_MS) are freed, so the queue still moves when the
 *   render thread never waits.
 * - Force: the queue is large or its oldest entry old (CS_FREE_SLICE_FORCE_PRESENTS presents). As Floor or Slack, and the oldest
 *   entry goes even when it does not fit: one item a window.
 * - Drain: over the VRAM target, a loading screen, or a very large queue. Everything goes at once.
 *
 * CS_FREE_SLICE_WORKER_MB (a test switch, off by default) sends frees of that many MiB or more to a worker thread instead,
 * to measure what a large free costs elsewhere.
 *
 * Kept-for-reuse memory stays in the pools' own small byte caps; the queue is the only place freed memory waits, and the
 * levels bound it. A failed allocation frees the queue in BasicRHI. CS_FREE_SLICE=0 frees where the memory is released, as
 * before.
 */
namespace RenderGraph::Engine::Native::FreeSlice
{
	enum class Window : std::uint8_t
	{
		Pace,      // the render thread's frame latency wait (NativeState::PaceQueuedPresent)
		Limiter,   // a frame limiter's sleep moved before the render thread's next frame (exact length)
		Unrouted,  // after a present the render thread did not make (menus, loading screens)
		Present,   // after a routed present when no Pace window ran since the last (a present not queued): Floor, Force or Drain only
		PresentWait,  // the render thread's wait for the previous present, while the submission thread is still in that present's own
		              // waits (its frame latency on D3D12, the swap chain slot). It ends when the submission thread starts the present's copy.
		Reflex,       // before Reflex's sleep: its wake time is absolute, so the sleep is shorter by what the slice took
		Inactive,     // the deactivated game's 50 ms pace (exact length)
		Count
	};

	/** @brief Whether frees are deferred to the slices: native mode with CS_FREE_SLICE not 0. The first true turns BasicRHI's queue on. Any thread. */
	bool On();

	/**
	 * @brief Starts a window on the calling thread: reads the queue, chooses the level and the budget. a_exactMs is a window's
	 * known length (Limiter). Drain frees everything here. Pair with End on the same thread.
	 */
	void Begin(Window a_window, double a_exactMs = -1.0);
	/**
	 * @brief Frees queued items while they fit the budget. a_ready (with a_ctx) is the wait's own condition: once true the wait is
	 * over, so Slack stops; Floor and Force still spend their budget, unless a_stopWhenReady (the PresentWait window, where freeing
	 * after its end would delay the present's copy). Null: no condition (a fixed-length window).
	 */
	void Run(bool (*a_ready)(void*) = nullptr, void* a_ctx = nullptr, bool a_stopWhenReady = false);
	/**
	 * @brief Ends the window, after the wait that followed the slice. Records the would-be wait and plots. Returns the slice's ms.
	 * a_readyAtNs: when the wait's condition turned true (steady_clock nanoseconds), if the caller knows and the slice did not see it.
	 */
	double End(std::int64_t a_readyAtNs = 0);
	/** @brief A window that had nothing to wait for this frame: its history records a wait of 0. The consuming thread. */
	void NoWait(Window a_window);
	/** @brief The waits change (a new swap chain, vsync, a parked render thread): the windows' histories start again. Any thread. */
	void ResetHistory();

	/** @brief After every present, on the presenting thread: the queue's epoch, the pending bytes the VRAM target's readers subtract, the stats line. a_unrouted runs an Unrouted window. */
	void AfterPresent(bool a_unrouted);

	/** @brief The next window drains the queue (pressure seen elsewhere). Any thread. */
	void RequestDrain();
	/** @brief The driver budget the Drain size limit is a share of. Any thread. */
	void NoteBudget(std::uint64_t a_bytes);
}
