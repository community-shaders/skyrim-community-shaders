#pragma once

/**
* @brief The clears of engine targets, and two copies of them, as graph passes. Each target is one pass at each place of a frame that clears
* it, declared at Setup. A clear only opens the pass's run gate and stages its colour.
*
* CS makes nearly all of them itself. Those of the loading screens' and the main menu's loop come from the engine's own call sites
* (SkeletonHooks.cpp), where another plugin's clears arrive too: one without a place is dropped, with a log line per target.
*/

#include <functional>

namespace RenderGraph::Engine::Skeleton
{
	void Install();

	/** @brief At State::Setup, once the graph is up and the engine's targets moved. */
	void Setup();

	/** @brief At each Renderer::Begin. A shadow map clear still waiting from the last frame is a tap error and is dropped. */
	void BeginFrame();

	// Render owner. A clear or copy that nothing in the frame runs is a tap error.

	/** @brief a_submitted runs once the clear's stage was submitted, and never for a clear that is dropped. */
	void ClearColour(RE::RENDER_TARGET a_target, const float a_colour[4], std::function<void()> a_submitted = {});

	/** @brief Clears to depth 1 and stencil 0, with D3D11 clear flags. */
	void ClearDepth(RE::RENDER_TARGET_DEPTHSTENCIL a_target, std::uint32_t a_flags, std::uint32_t a_slice = 0);

	/** @brief kMAIN into its copy, as SetRenderTarget's force-copy restore (SRTM_FORCE_COPY_RESTORE) of kMAIN makes it. */
	void CopyMain();
}
