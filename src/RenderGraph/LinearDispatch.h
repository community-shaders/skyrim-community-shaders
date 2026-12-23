#pragma once

#include <cstdint>

/**
* @brief Dispatches over a list whose length has no small limit.
*
* D3D12 allows, and Vulkan guarantees, only 65535 thread groups in a dimension. A longer list wraps into rows along Y. The shader gets its
* element back with LinearThread (Common/LinearDispatch.hlsli). The last row is dispatched whole, so the shader skips elements past the list.
*/
namespace RenderGraph
{
	// Must match kMaxGroupsPerAxis in Common/LinearDispatch.hlsli.
	inline constexpr std::uint32_t kMaxGroupsPerAxis = 65535;

	struct GroupGrid
	{
		std::uint32_t x = 0, y = 1;
	};

	/** @brief a_groups groups in rows of kMaxGroupsPerAxis. One row holds them as they are. */
	constexpr GroupGrid LinearGroups(std::uint32_t a_groups)
	{
		if (a_groups <= kMaxGroupsPerAxis)
			return { a_groups, 1 };
		return { kMaxGroupsPerAxis, (a_groups - 1) / kMaxGroupsPerAxis + 1 };
	}
}
