#pragma once

#include <dxgi.h>

#include <cstdint>

/**
 * @brief The one frame-rate limiter of native's render thread. It waits once, before the frame reads its input and the late look, so what a
 * frame shows does not age by the wait.
 *
 * It holds the tightest of CS's own limits, the engine lock's and SSE Display Tweaks'. Two limiters on one frame drift against each other
 * even at the same rate, so:
 * - While Reflex sleeps, it gets the limit and nothing else waits.
 * - Display Tweaks waits inside Renderer::End, in a function of its own that then presents. The render thread's present goes past that
 *   function (TookOver). Menus and loading screens, which other threads present, still go through it.
 *
 * Near the GPU's limit a frame-rate cap alone lets frames queue up for the GPU: each frame slower than the cap leaves the next one waiting.
 * So the limiter also keeps at most one finished frame waiting for the GPU (FollowsGpu), whatever latency the engine asked for.
 *
 * CS_FRAME_LIMITER=0 turns it off: Reflex then holds the limits even with its low-latency mode off, and Display Tweaks its own.
 */
namespace RenderGraph::Engine::Native::FrameLimiter
{
	/** @brief Any thread. */
	bool On();

	/** @brief Whether Reflex paces the render thread's next frame, and CS's limiter does not. Render thread. */
	bool ReflexPaces();

	/** @brief The limit in rendered frames a second, 0 for none. Any thread. */
	void SetLimit(double a_fps);

	/** @brief Render thread, before a frame, once the GPU has room for it. a_reflex: Reflex paces this frame, and this one only notes it. */
	void Pace(bool a_reflex);

	/** @brief Render thread, right after Reflex's sleep, so that this limiter goes on from there when Reflex is turned off. */
	void NoteStart();

	/** @brief Whether the limit set the start of this frame: false without a limit, and when the frame came later than it allows. Render thread. */
	bool HoldsRate();

	/** @brief Whether at most one frame may wait for the GPU. Render thread. */
	bool FollowsGpu();

	/** @brief Whether the render thread's presents go past Display Tweaks' limiter. Any thread. */
	bool TookOver();

	/** @brief CS's Present hook: the arguments Display Tweaks presents with, which the render thread's presents go on using. */
	void NotePresentArguments(UINT a_syncInterval, UINT a_flags);

}
