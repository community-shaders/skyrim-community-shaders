#pragma once

#include "SceneRenderer/Api/DepthPyramid.h"
#include "SceneRenderer/Api/Passes.h"

#include <rhi.h>

#include <cstdint>
#include <memory>
#include <string_view>

namespace SceneRenderer::Extensions
{
	// The main pyramid's graph name and its counter's.
	inline constexpr std::string_view kDepthPyramid = "cs.dclf.hzb", kDepthPyramidCounter = "cs.dclf.hzb-counter";

	// Render thread, at graph build. The state setup made for a_context's main resources.
	const std::shared_ptr<const void>& DepthPyramidState(const Api::PassContext& a_context);
	template <class T>
	std::shared_ptr<const T> DepthPyramidState(const Api::PassContext& a_context)
	{
		return std::static_pointer_cast<const T>(DepthPyramidState(a_context));
	}
}
