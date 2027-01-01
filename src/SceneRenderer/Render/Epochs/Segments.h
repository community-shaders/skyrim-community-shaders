#pragma once

#include "RenderGraph/RenderGraphRuntime.h"

namespace SceneRenderer
{
	/** @brief The core knows DCLF's epochs only as its fragment source's segments (Frame::Revision::RegisterFragmentSource). */
	constexpr bool IsDclfSegment(RenderGraphRuntime::Segment a_segment)
	{
		return a_segment < RenderGraphRuntime::Segment::Declared;
	}
}
