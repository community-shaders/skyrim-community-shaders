#pragma once

#include <cstddef>
#include <cstdint>

namespace SceneRenderer::Draws
{
	/**
	 * @brief A recording's place in RevisionRecordings. The a_variants own variants run fastest, one set of them per subset of absent hosted
	 * epochs, with the lowest hosted epoch as the lowest bit. RequestRecordings makes them in this order.
	 */
	constexpr std::size_t RecordingIndex(std::uint32_t a_hosted, std::size_t a_variants, std::size_t a_variant, std::uint32_t a_drawn)
	{
		std::size_t absent = 0, dimension = 0;
		for (std::uint32_t rest = a_hosted; rest; rest &= rest - 1, ++dimension)
			if (!(a_drawn & rest & (0u - rest)))
				absent |= std::size_t(1) << dimension;
		return a_variant + a_variants * absent;
	}
}
