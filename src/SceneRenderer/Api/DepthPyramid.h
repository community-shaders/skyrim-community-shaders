#pragma once

#include <memory>

namespace SceneRenderer::Api
{
	/**
	 * @brief The state of the pass that builds the depth pyramid (HZB) Core's cull tests against, which the pass gets back from
	 * Extensions::DepthPyramidState. Core makes the pyramid and its counter. Mip 0 is half the depth's next power of two on each side, so
	 * log2 of a screen extent picks a mip. Render thread or, for a new display size, the build executor. Features/GpuOcclusion defines it.
	 */
	std::shared_ptr<const void> SetUpDepthPyramid();
}
