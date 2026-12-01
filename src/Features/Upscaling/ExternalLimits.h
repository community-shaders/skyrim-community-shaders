#pragma once

/**
 * @brief The frame-rate caps that run on the thread calling Renderer::End, folded into CS's limiter.
 *
 * Renderer::End busy-waits to 1/61 s while bLockFramerate:Display is on, and SSE Display Tweaks replaces its Present call with
 * one that busy-waits to its FramerateLimit first (time-pacing.md, third-party-patches.md). Both wait after the frame is recorded,
 * on CS's render thread in native mode and on the main thread otherwise, on top of Reflex's sleep before the frame. When Reflex
 * paces, CS takes their limit as its own: bLockFramerate goes off, and Display Tweaks' limit joins Reflex's, so its own wait finds
 * the frame already late and returns at once. Without Reflex nothing changes, and the engine's or Display Tweaks' wait stays the
 * only limiter.
 */
namespace ExternalLimits
{
	/**
	* @brief The rendered frame rate the engine's lock or SSE Display Tweaks would hold, 0 for none. The first call reads Display
	* Tweaks' INI files (its own, then its _custom override) and, when Reflex can pace, turns bLockFramerate off. Main thread.
	*/
	double RenderedFrameRateLimit();

	/** @brief The tighter of two rendered frame-rate limits, where 0 means none. */
	double Tighter(double a_limit, double a_other);
}
