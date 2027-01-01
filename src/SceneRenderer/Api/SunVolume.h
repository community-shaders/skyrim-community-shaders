#pragma once

#include <cstdint>

namespace SceneRenderer::Api
{
	class SunCascadeSink;
	class SunEntryPlanesSink;

	// The sun's cull volumes as DCLF's own views have them this frame. Features/Shadows/Sun defines both.

	/** @brief Render thread, once per colour commit. Puts nothing when the sun did not set up its views this frame. */
	void SampleSunCascades(SunCascadeSink& a_sink);
	/** @brief Render thread. The full-frustum cull's planes. Puts nothing without a sun. */
	void SampleSunEntryPlanes(SunEntryPlanesSink& a_sink);
}
