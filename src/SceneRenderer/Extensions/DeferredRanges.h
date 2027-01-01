#pragma once

// A key outside a DeferredRanges family is in no range.

#include "SceneRenderer/Api/DeferredRanges.h"
#include "SceneRenderer/Scene/Model/Records.h"

#include <array>
#include <cstddef>
#include <cstdint>

namespace SceneRenderer::Extensions
{
	inline constexpr std::size_t kDeferredRanges = Api::kDeferredRanges;

	using DeferredRangeSet = std::array<Api::DeferredRangeContribution, kDeferredRanges>;

	// After the program families. Fatal if a range is missing, or its family is not a DeferredRanges build.
	void ResolveDeferredRanges(const DeferredRangeSet& a_registered);
	const DeferredRangeSet& DeferredRanges();

	struct DeferredDraws
	{
		std::uint32_t ranges = 0;
		std::array<std::uint8_t, kDeferredRanges> stencilRef{};
	};
	DeferredDraws DeferredDrawsOf(const PipelineKey& a_key);
}
