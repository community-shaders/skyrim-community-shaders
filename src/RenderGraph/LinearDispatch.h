#pragma once

#include <cstdint>

/**
* @brief Dispatches over a list longer than the 65535 groups per dimension that D3D12 allows and Vulkan guarantees. It wraps into rows
* along Y, and the shader gets its element back with LinearThread. The last row is whole, so the shader skips elements past the list.
*/
namespace RenderGraph
{
	// Must match kMaxGroupsPerAxis in Common/LinearDispatch.hlsli.
	inline constexpr std::uint32_t kMaxGroupsPerAxis = 65535;

	struct GroupGrid
	{
		std::uint32_t x = 0, y = 1;
	};

	constexpr GroupGrid LinearGroups(std::uint32_t a_groups)
	{
		if (a_groups <= kMaxGroupsPerAxis)
			return { a_groups, 1 };
		return { kMaxGroupsPerAxis, (a_groups - 1) / kMaxGroupsPerAxis + 1 };
	}
}
