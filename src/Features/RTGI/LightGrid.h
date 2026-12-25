#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <vector>

namespace RTGIScene
{
	/**
	 * @brief Lists for each part of the world the lights that reach it, so that a hit need not ask them all.
	 *
	 * The grid lies around all lights, relative to the camera as they are. What lies outside is reached by none.
	 * A list keeps the order of the lights.
	 */
	class LightGrid
	{
	public:
		static constexpr std::uint32_t kHeader = 8;  ///< Words before the starts of the lists. Mirrors Shading.hlsli
		static constexpr std::array<std::uint32_t, 3> kMostCells{ 32, 32, 16 };
		static constexpr std::uint32_t kMostListed = 1u << 15;
		static constexpr std::uint32_t kMostWords = kHeader + kMostCells[0] * kMostCells[1] * kMostCells[2] + 1 + kMostListed;

		struct Sphere
		{
			float x, y, z, radius;
		};

		/** @brief Sorts the lights in. The result stays until the next call: the corner, one over the side of a cell and
		 *  the counts of cells, then where the list of each cell starts, then the lists. */
		std::span<const std::uint32_t> Place(std::span<const Sphere> a_lights);

	private:
		struct Entry
		{
			std::uint32_t cell, light;
		};

		bool Sort(std::span<const Sphere> a_lights, const std::array<float, 3>& a_corner, const std::array<std::uint32_t, 3>& a_counts, float a_side);

		std::vector<Entry> entries;
		std::vector<std::uint32_t> words;
	};
}
