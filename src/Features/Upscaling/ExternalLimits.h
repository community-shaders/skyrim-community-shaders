#pragma once

/**
 * @brief The frame-rate caps that run on the thread calling Renderer::End, folded into CS's limiter, and that limiter's part for the
 * frames that native's render thread does not draw.
 *
 * Renderer::End busy-waits to 1/61 s while bLockFramerate:Display is on, and SSE Display Tweaks replaces its Present call with
 * one that busy-waits to its FramerateLimit first. Both wait after the frame is recorded, on top of Reflex's sleep before it.
 * - On native's render thread CS's one limiter holds both before the frame (RenderGraph/Native/FrameLimiter.h). The rest is for the
 *   frames other threads present, and for CS_FRAME_LIMITER=0.
 * - bLockFramerate: CS turns it off and holds its rate, through Reflex where that is supported, else at the Present hook's entry
 *   (WaitAtPresent). The engine measures from the moment the last Present returned, so CS's work inside the Present hook would add to
 *   every frame.
 * - Display Tweaks: where CS's limiter does not take it over, its wait stays the limiter while the render thread runs, which moves the
 *   waits inside End to before the next frame (EndWaitMover).
 * - CS's own limits (Upscaling::GetRenderedFrameRateLimit): without Reflex, WaitAtPresent holds them for the frames that another thread
 *   presents: all of them with the multithreaded engine off, else those of pausing menus, the map and loading screens.
 */
namespace ExternalLimits
{
	/**
	* @brief The rendered frame rate the engine's lock or SSE Display Tweaks would hold, 0 for none. The first call reads Display
	* Tweaks' INI files and turns bLockFramerate off.
	*/
	double RenderedFrameRateLimit();

	/**
	* @brief The presenting thread, at the Present hook's entry. Holds the engine lock's rate, while CS holds it in place of
	* bLockFramerate, and CS's own limits, as far as neither FrameLimiter nor Reflex does. Returns once the limit's interval has passed
	* since the previous call returned. A frame already late starts the interval again rather than catching up. Returns the time waited.
	*/
	std::chrono::steady_clock::duration WaitAtPresent();

	/** @brief The tighter of two rendered frame-rate limits, where 0 means none. */
	double Tighter(double a_limit, double a_other);
}
