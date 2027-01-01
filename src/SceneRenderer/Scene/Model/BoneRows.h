#pragma once

// How many skeleton rows the tables sized by them hold.

#include <cstdint>

namespace SceneRenderer::BoneRows
{
	/** @brief The tables are sized in steps of this many. */
	inline constexpr std::uint32_t kStep = 4096;

	/**
	 * @brief The rows to hold, when a_held are held and the blocks end at a_top. Never less than a_top, so a resize moves no block.
	 * It shrinks once the blocks need half of what is held or less. So after a shrink the need has to halve again before the next.
	 */
	constexpr std::uint32_t Capacity(std::uint32_t a_held, std::uint32_t a_top)
	{
		const std::uint32_t steps = a_top / kStep + (a_top % kStep != 0);
		const std::uint32_t need = (steps ? steps : 1) * kStep;
		if (a_top > a_held)
			return need;
		return need <= a_held / 2 ? need : a_held;
	}
}
