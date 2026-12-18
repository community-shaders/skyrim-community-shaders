#pragma once

// The hierarchical depth (HZB) Core's cull tests against, built by a feature.
// Core owns the pyramids (the main view's and each two-pass view set's), the test in HzbTest.hlsli, the latch words and the phase 2
// block. The producer switches them on and owns the pass that builds the main view's.

#include <cstdint>
#include <memory>
#include <string_view>

namespace SceneRenderer::Api
{
	// Defined in SceneRenderer/Extensions/DepthPyramid.h.
	class DepthPyramidSetup;

	/**
	 * @brief The pyramid's producer. One contribution only. Without one there are no pyramids, and every cull is frustum only.
	 * Core makes the main view's pyramid, named resource, with its counter, named scratchResource. Mip 0 is half the depth's next
	 * power of two on each side, which lets a mip be picked from a screen extent by log2 alone.
	 * setup runs on the render thread when Core makes the main view's resources, including after a target change, and on the
	 * build executor when Core makes them for a new display size. It must be safe on both. It returns the producer's state for
	 * its pass (Extensions::DepthPyramidState).
	 */
	struct DepthPyramidContribution
	{
		std::string_view resource;         // the main pyramid's graph name
		std::string_view scratchResource;  // its counter's graph name
		std::shared_ptr<const void> (*setup)(const DepthPyramidSetup& a_setup) = nullptr;
	};
}
