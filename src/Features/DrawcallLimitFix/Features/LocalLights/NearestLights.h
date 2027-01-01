#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <numeric>
#include <span>
#include <vector>

namespace DCLF
{
	/** @brief The a_room lights whose spheres come nearest to a_eye, as indices in the list's order, since a draw takes the first lights that reach it. */
	template <class Light>
	std::vector<std::uint32_t> NearestLights(std::span<const Light> a_lights, const float (&a_eye)[3], std::size_t a_room)
	{
		std::vector<std::uint32_t> kept(a_lights.size());
		std::iota(kept.begin(), kept.end(), 0u);
		if (kept.size() <= a_room)
			return kept;
		std::vector<float> gaps(a_lights.size());
		for (std::size_t i = 0; i < gaps.size(); ++i) {
			const auto& light = a_lights[i];
			const float x = light.position[0] - a_eye[0], y = light.position[1] - a_eye[1], z = light.position[2] - a_eye[2];
			gaps[i] = std::sqrt(x * x + y * y + z * z) - light.radius;
		}
		std::nth_element(kept.begin(), kept.begin() + static_cast<std::ptrdiff_t>(a_room), kept.end(),
			[&](std::uint32_t a_one, std::uint32_t a_two) { return gaps[a_one] != gaps[a_two] ? gaps[a_one] < gaps[a_two] : a_one < a_two; });
		kept.resize(a_room);
		std::sort(kept.begin(), kept.end());
		return kept;
	}
}
