#pragma once

// Core's depth pyramid (HZB), the main view's. The gpu-occlusion feature switches it on by registering its producer
// (Api/DepthPyramid.h).

#include <ORGModuleServices/Passes/HzbPass.h>

#include <array>
#include <memory>
#include <string_view>

namespace org
{
	class Buffer;
	class PixelBuffer;
}

namespace SceneRenderer::Draws
{
	/** @brief The camera a pyramid was last built with, so a cull can test last frame's depth with it. Render thread. */
	struct PyramidHistory
	{
		std::array<float, 16> viewProj{};  // as LatchCullCamera takes it
		std::array<float, 3> eye{};
		bool valid = false;  // false until a build has used the camera
	};

	/** @brief Its texture holds history, so it is never aliased. */
	struct DepthPyramid
	{
		std::shared_ptr<org::PixelBuffer> texture;
		std::shared_ptr<org::Buffer> counter;  // SPD's finished groups, a word per layer
		org::services::HzbLayout layout;
		PyramidHistory history;
	};

	/** @brief Render thread or the build executor. Null without a producer or a size. The first user zeroes the counter before the build. */
	std::shared_ptr<DepthPyramid> MakeDepthPyramid(std::string_view a_name, const org::services::HzbLayout& a_layout);
}
