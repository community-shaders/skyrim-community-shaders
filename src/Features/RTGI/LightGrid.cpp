#include "LightGrid.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>

namespace RTGIScene
{
	namespace
	{
		constexpr float kLeastSide = 256.0f, kShareOfReach = 0.5f;
		constexpr float kRounding = 1.0f;  // Units of padding, as rounding in the shader may select a neighbouring cell
	}

	bool LightGrid::Sort(std::span<const Sphere> a_lights, const std::array<float, 3>& a_corner, const std::array<std::uint32_t, 3>& a_counts, float a_side)
	{
		entries.clear();
		for (std::uint32_t light = 0; light < a_lights.size(); ++light) {
			const auto& sphere = a_lights[light];
			if (!(sphere.radius > 0.0f))
				continue;
			const float reach = sphere.radius + kRounding;
			const std::array<float, 3> center{ sphere.x - a_corner[0], sphere.y - a_corner[1], sphere.z - a_corner[2] };
			std::array<std::uint32_t, 3> first{}, last{};
			for (std::uint32_t axis = 0; axis < 3; ++axis) {
				const float most = static_cast<float>(a_counts[axis] - 1);
				first[axis] = static_cast<std::uint32_t>(std::clamp(std::floor((center[axis] - reach) / a_side), 0.0f, most));
				last[axis] = static_cast<std::uint32_t>(std::clamp(std::floor((center[axis] + reach) / a_side), 0.0f, most));
			}
			const auto away = [&](std::uint32_t a_axis, std::uint32_t a_cell) {
				const float low = static_cast<float>(a_cell) * a_side, distance = std::max({ low - center[a_axis], center[a_axis] - low - a_side, 0.0f });
				return distance * distance;
			};
			for (std::uint32_t z = first[2]; z <= last[2]; ++z) {
				const float awayZ = away(2, z);
				for (std::uint32_t y = first[1]; y <= last[1]; ++y) {
					const float awayYZ = awayZ + away(1, y);
					for (std::uint32_t x = first[0]; x <= last[0]; ++x) {
						if (awayYZ + away(0, x) > reach * reach)
							continue;
						if (entries.size() == kMostListed)
							return false;
						entries.push_back({ x + a_counts[0] * (y + a_counts[1] * z), light });
					}
				}
			}
		}
		return true;
	}

	std::span<const std::uint32_t> LightGrid::Place(std::span<const Sphere> a_lights, std::span<const std::uint8_t, kRooms> a_rooms)
	{
		constexpr float kFar = std::numeric_limits<float>::max();
		float reach = 0.0f;
		std::uint32_t reaching = 0;
		std::array<float, 3> low{ kFar, kFar, kFar }, high{ -kFar, -kFar, -kFar };
		for (const auto& sphere : a_lights) {
			if (!(sphere.radius > 0.0f))
				continue;
			reach += sphere.radius;
			++reaching;
			const std::array<float, 3> center{ sphere.x, sphere.y, sphere.z };
			for (std::uint32_t axis = 0; axis < 3; ++axis) {
				low[axis] = std::min(low[axis], center[axis] - sphere.radius - kRounding);
				high[axis] = std::max(high[axis], center[axis] + sphere.radius + kRounding);
			}
		}
		words.assign(kHeader + 1, 0);
		if (!reaching)
			return words;

		// Cells much smaller than the lights would only repeat them in many lists
		float side = std::max(kLeastSide, kShareOfReach * reach / static_cast<float>(reaching));
		for (std::uint32_t axis = 0; axis < 3; ++axis)
			side = std::max(side, (high[axis] - low[axis]) / static_cast<float>(kMostCells[axis]));
		std::array<std::uint32_t, 3> counts{};
		// Doubles the cell size until the lists fit. A single cell always fits all lights
		for (;; side *= 2.0f) {
			for (std::uint32_t axis = 0; axis < 3; ++axis)
				counts[axis] = std::clamp(static_cast<std::uint32_t>(std::ceil((high[axis] - low[axis]) / side)), 1u, kMostCells[axis]);
			if (Sort(a_lights, low, counts, side))
				break;
		}

		const std::uint32_t cells = counts[0] * counts[1] * counts[2], lists = kHeader + cells + 1;
		words.assign(lists + entries.size(), 0);
		for (std::uint32_t axis = 0; axis < 3; ++axis) {
			words[axis] = std::bit_cast<std::uint32_t>(low[axis]);
			words[4 + axis] = counts[axis];
		}
		words[3] = std::bit_cast<std::uint32_t>(1.0f / side);
		std::memcpy(words.data() + kPlacement, a_rooms.data(), a_rooms.size_bytes());
		// Counting sort by cell. Inserting advances each offset to the start of the next list, so shift them back afterwards
		auto* starts = words.data() + kHeader;
		for (const auto& entry : entries)
			++starts[entry.cell + 1];
		for (std::uint32_t cell = 0; cell < cells; ++cell)
			starts[cell + 1] += starts[cell];
		for (const auto& entry : entries)
			words[lists + starts[entry.cell]++] = entry.light;
		for (std::uint32_t cell = cells; cell > 0; --cell)
			starts[cell] = starts[cell - 1];
		starts[0] = 0;
		return words;
	}
}
