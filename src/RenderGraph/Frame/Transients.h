#pragma once

#include "RenderGraph/Frame/FrameDescription.h"
#include "RenderGraph/Frame/Recipe.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace org
{
	class GraphHost;
}

/**
 * @brief One memory arena for the whole frame's transients. Those whose spans do not overlap share bytes; ORG derives the span of a
 * resource several stages use from the graphs that declare it. A resource starts its span Undefined, so the span's first pass must write it.
 */
namespace RenderGraph::Frame::Transients
{
	/** @brief Frame positions, inclusive. Empty for a transient nothing uses yet. */
	struct Span
	{
		std::uint32_t first = 0, last = 0;
		bool Empty() const { return first > last; }
	};

	/** @brief Such as "pre-main to deferred+water". */
	std::string Describe(Span a_span);

	void Install(org::GraphHost& a_host);

	/** @brief A frame transient's label and current span. Empty for anything else. Any thread. */
	std::optional<std::pair<std::string, Span>> FrameTransientOf(std::string_view a_name);
}
