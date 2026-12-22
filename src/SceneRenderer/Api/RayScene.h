#pragma once

// What passes outside DCLF need to trace the ray scene (docs/development/ray-scene.md). They ask DrawcallLimitFix::GetRayScene for it.

#include <cstdint>
#include <string_view>

namespace SceneRenderer::Api
{
	/** @brief The ray scene as a consumer sees it. Everything a shader needs is reached through the published buffer kFrameId. */
	struct RaySceneAccess
	{
		/** @brief The published resource a tracing pass declares as read (PublishedResources). It orders the pass after the frame's build. */
		static constexpr std::string_view kFrameId = "RayScene::Frame";

		bool available = false;  // this session keeps a ray scene, and kFrameId is published
		bool built = false;      // this frame's depth epoch built it. A pass may trace only in such a frame, after that epoch.

		// With the checks on (CS_DCLF_RAY_SCENE_VERIFY): the camera rays through the 8x8 tiles' centres in the last agreement check, and
		// how many of them hit. Zero before one.
		std::uint32_t verifiedRays = 0, verifiedHits = 0;
	};
}
