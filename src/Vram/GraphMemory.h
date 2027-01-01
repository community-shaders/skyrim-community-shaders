#pragma once

#include <ORGModuleServices/Memory/DeviceHeaps.h>

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

/** @brief The device's memory through BasicRHI's budget (VK_EXT_memory_budget), and ORG's allocator by owner label. Empty without the render
*  graph. Any thread. */
namespace Vram::GraphMemory
{
	using Segment = org::services::memory::HeapSegment;
	using Heaps = org::services::memory::DeviceHeaps;
	using Owner = org::services::memory::AllocationOwner;

	/** @brief Both groups are invalid without the render graph. */
	Heaps ReadHeaps();

	/** @brief Every owner label with live allocations. An empty label is ORG's own. */
	std::vector<Owner> ReadOwners();

	/** @brief Allocations that asked for video memory and were placed in system memory. */
	std::uint64_t SpilledBytes();

	/** @brief A label is an owner path already ("Game/Textures/landscape"); an empty one is "ORG/Allocator". */
	std::string OwnerPath(std::string_view a_label);
}
