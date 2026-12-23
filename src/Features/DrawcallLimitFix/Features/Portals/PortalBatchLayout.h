#pragma once

#include <cstdint>
#include <stdexcept>
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "RenderGraph/LinearDispatch.h"

namespace DCLF::Portals
{
	/** @brief The dispatch over a_elements in groups of a_width, wrapped into rows (RenderGraph::LinearGroups). */
	inline ::RenderGraph::GroupGrid DispatchFor(std::uint32_t a_elements, std::uint32_t a_width)
	{
		if (!a_width)
			throw std::logic_error("portal batch: zero workgroup width");
		const auto groups = (std::uint64_t(a_elements) + a_width - 1) / a_width;
		if (groups > 65535ull * 65535ull)
			throw std::overflow_error("portal batch: dispatch range exhausted");
		return ::RenderGraph::LinearGroups(static_cast<std::uint32_t>(groups));
	}
}
