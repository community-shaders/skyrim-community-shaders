#pragma once

#include <cstdint>
#include <functional>

/**
 * @brief Runs driver memory frees in time the presenting thread would otherwise wait. On NVIDIA a free takes a driver lock that command
 * recording on every thread needs, so BasicRHI queues them (Device::SetDeferredFrees) and the render thread frees them in its own
 * waits, inside a budget a little under the predicted wait.
 *
 * Each window picks a level from the queue's size and age and from memory pressure:
 * - Slack: the predicted wait less a margin, until the wait is over.
 * - Floor: a predicted wait under 0.5 ms. Only items that fit kFloorMs, so that the queue still moves.
 * - Force: a large or old (60 presents) queue. As Floor or Slack, but its first free is the oldest entry, whatever its size, when that
 *   is 60 presents old or nothing fits.
 * - Drain: over the VRAM target, in a loading screen, or a very large queue. Frees everything.
 */
namespace RenderGraph::Engine::Native::FreeSlice
{
	enum class Window : std::uint8_t
	{
		Pace,         // the frame latency wait (Presentation::Pace)
		Limiter,      // a frame limiter's sleep, of known length
		Unrouted,     // after a present the render thread did not make (menus, loading screens)
		Present,      // after a routed present without a Pace window since the last: never Slack
		PresentWait,  // the wait for the previous present while the submission thread is in its own waits. Ends when its copy starts
		Reflex,       // shortens Reflex's sleep, whose wake time is absolute
		Inactive,     // the deactivated game's 50 ms pace, of known length
		Count
	};

	/** @brief Whether frees are deferred. The first true turns BasicRHI's queue on. Any thread. */
	bool On();

	/** @brief Chooses the level and budget. a_exactMs is the window's known length. Drain frees everything here. End on the same thread. */
	void Begin(Window a_window, double a_exactMs = -1.0);
	/**
	 * @brief Frees items while they fit the budget. a_ready tells whether the wait is over: Slack then stops, and Floor and Force only with
	 * a_stopWhenReady, for a window whose end must not be delayed.
	 */
	void Run(const std::function<bool()>& a_ready = {}, bool a_stopWhenReady = false);
	/** @brief After the wait that followed. Returns the slice's ms. a_readyAtNs: when the wait's condition turned true (steady_clock), if known. */
	double End(std::int64_t a_readyAtNs = 0);
	/** @brief The window had nothing to wait for this frame. The consuming thread. */
	void NoWait(Window a_window);
	/** @brief When the waits change (a new swap chain, vsync, a parked render thread). Any thread. */
	void ResetHistory();

	/** @brief After every present, on the presenting thread. a_unrouted runs an Unrouted window. */
	void AfterPresent(bool a_unrouted);

	/** @brief The next window drains the queue. Any thread. */
	void RequestDrain();
}
