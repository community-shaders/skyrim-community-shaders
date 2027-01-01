#pragma once

// What passes outside DCLF need to trace the ray scene (Common/RayScene.hlsli), from DrawcallLimitFix::GetRayScene.

#include <cstdint>
#include <string_view>

namespace SceneRenderer::Api
{
	struct RaySceneAccess
	{
		/**
		 * @brief The published buffer (PublishedResources) through which a shader reaches everything. Declaring it as read orders a pass after
		 * the build. It holds the indices of all other buffers, which change when the scene grows, so keep none.
		 */
		static constexpr std::string_view kFrameId = "RayScene::Frame";

		bool available = false;  // this session keeps a ray scene
		bool built = false;      // this frame's depth epoch built it. A pass may trace only in such a frame, after that epoch.
	};
}
