#pragma once

/**
 * @brief The frame-rate caps that run on the thread calling Renderer::End, folded into CS's limiter.
 *
 * Renderer::End busy-waits to 1/61 s while bLockFramerate:Display is on, and SSE Display Tweaks replaces its Present call with
 * one that busy-waits to its FramerateLimit first. Both wait after the frame is recorded,
 * on CS's render thread in native mode and on the main thread otherwise, on top of Reflex's sleep before the frame. When Reflex
 * paces, CS takes their limit as its own: bLockFramerate goes off, and Display Tweaks' limit joins Reflex's, so its own wait finds
 * the frame already late and returns at once. With native's render thread, Reflex does not take Display Tweaks' limit: the wait is
 * measured and moved to before the frame, with or without Reflex (EndWaitMover).
 *
 * Without either, Display Tweaks' wait stays the limiter: it measures from its own last wait, so CS's present work counts toward
 * its interval. The engine's lock does not: it measures from the moment the last Present returned, so CS's work inside the Present
 * hook adds to every frame (16.4 ms of lock plus ~3.5 ms of present work held 50 fps, not 61). Without Reflex, CS therefore turns
 * bLockFramerate off as well and holds the same interval itself at the Present
 * hook's entry, where the engine's wait ended, measured from one Present call to the next (WaitAtPresent).
 */
namespace ExternalLimits
{
	/**
	* @brief The rendered frame rate the engine's lock or SSE Display Tweaks would hold, 0 for none. The first call reads Display
	* Tweaks' INI files (its own, then its _custom override) and turns bLockFramerate off: Reflex holds its limit where it paces,
	* WaitAtPresent elsewhere. Main thread.
	*/
	double RenderedFrameRateLimit();

	/**
	* @brief The engine lock's wait, while CS holds it in place of bLockFramerate (Reflex cannot pace): returns once 1/61 s has
	* passed since the previous call returned, so the interval covers the whole frame, CS's present work included. A frame already
	* late returns at once and starts the interval again rather than catching up. Returns the time waited. The presenting thread, at
	* the Present hook's entry.
	*/
	std::chrono::steady_clock::duration WaitAtPresent();

	/** @brief The tighter of two rendered frame-rate limits, where 0 means none. */
	double Tighter(double a_limit, double a_other);
}
