#pragma once

// The order of the water displacement's passes in a frame, without engine types.

#include <cstdint>

namespace RenderGraph::Engine::ImageSpace
{
	/** @brief The passes of one displacement slot, in the order they run. */
	enum class DisplacementPass : std::uint8_t
	{
		TexOffset,
		Ripple,
		Heightmap,
	};

	/** @brief Even slots write the second texture of the displacement pair, odd ones the first. */
	constexpr bool SlotWritesSecond(std::uint32_t a_slot) { return a_slot % 2 == 0; }

	/** @brief The displacement slots a frame's steps took so far. */
	struct SlotCursor
	{
		std::uint32_t slots = 0;  // the build's
		std::uint32_t slot = 0;
		int pass = -1;  // the slot's last pass taken, or -1

		/** @brief Moves to the next a_pass that writes the pair's second or first texture. False when the build has none left. */
		constexpr bool Take(DisplacementPass a_pass, bool a_second)
		{
			const int wanted = static_cast<int>(a_pass);
			auto at = slot;
			if (SlotWritesSecond(at) != a_second)
				++at;
			else if (pass >= wanted)
				at += 2;
			if (at >= slots)
				return false;
			slot = at;
			pass = wanted;
			return true;
		}
	};
}
