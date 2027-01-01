#pragma once

#include <algorithm>
#include <array>
#include <cstdint>

namespace SceneRenderer
{
	/**
	 * @brief GeometryBuffers::lodEnds in rising order and inside a_indexCount. A mesh file can count more triangles in its levels than it has.
	 * The draws subtract one end from the next, and past the last index lie other meshes' in the shared index pool.
	 */
	[[nodiscard]] inline std::array<std::uint32_t, 2> ClampLodEnds(const std::array<std::uint32_t, 2>& a_ends, std::uint32_t a_indexCount)
	{
		const std::uint32_t first = (std::min)(a_ends[0], a_indexCount);
		return { first, std::clamp(a_ends[1], first, a_indexCount) };
	}
}
