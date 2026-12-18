#pragma once

// Handlers for the shadow epoch at the engine's shadow points. FrameDriver keeps the frame's bookkeeping and calls these where the work goes.

#include <cstdint>
#include <string_view>

namespace SceneRenderer::Api
{
	/**
	 * @brief The shadow epochs. One contribution only. Render thread, while DCLF runs.
	 *
	 * - beforeViewCoverage: once per render, when the render half has adopted the shadow view list and before it decides which views are drawn.
	 * - occlusionReady: returns whether this frame's shadow epoch can draw occlusion map a_map. When not, a_missing names what is
	 *   missing, and is empty when the scene holds nothing to draw into a map.
	 * - afterShadowMaps: runs the shadow epoch with the maps taken in a_maps, and returns the maps drawn.
	 */
	struct ShadowEpochsContribution
	{
		void (*beforeViewCoverage)() = nullptr;
		void (*beforeShadowMaps)() = nullptr;
		std::uint32_t (*afterShadowMaps)(std::uint32_t a_maps) = nullptr;
		bool (*occlusionReady)(std::uint32_t a_map, std::string_view& a_missing) = nullptr;
	};
}
