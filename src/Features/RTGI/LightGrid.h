#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <vector>

namespace RTGIScene
{
	/**
	 * @brief A world space grid with a list of the lights that reach each cell, for shading ray hits.
	 *
	 * The grid encloses the spheres of all lights, so positions outside it are unlit. Positions are relative to the camera.
	 * Lists keep the order of the lights.
	 */
	class LightGrid
	{
	public:
		static constexpr std::uint32_t kRooms = 256;
		static constexpr std::uint32_t kPlacement = 8;                     ///< Words that place the grid
		static constexpr std::uint32_t kHeader = kPlacement + kRooms / 4;  ///< Words before the list offsets. Mirrors Shading.hlsli
		static constexpr std::array<std::uint32_t, 3> kMostCells{ 32, 32, 16 };
		static constexpr std::uint32_t kMostListed = 1u << 15;
		static constexpr std::uint32_t kMostWords = kHeader + kMostCells[0] * kMostCells[1] * kMostCells[2] + 1 + kMostListed;

		struct Sphere
		{
			float x, y, z, radius;
		};

		/** @brief Builds the grid. a_rooms holds the bit of each room of the instances in the lights' room flags, or 0xFF
		 *  for a room that no light is limited to. Returns the buffer contents, valid until the next call: minimum corner, 1 / cell
		 *  size, cell counts and padding, then the rooms, the start offset of each cell's list, and the light indices. */
		std::span<const std::uint32_t> Place(std::span<const Sphere> a_lights, std::span<const std::uint8_t, kRooms> a_rooms);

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
