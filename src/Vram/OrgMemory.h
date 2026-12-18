#pragma once

#include <ORGModuleServices/Memory/DeviceHeaps.h>

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

/**
 * @brief VRAM attribution's view of BasicRHI and ORG: the device's memory through BasicRHI's memory budget
 * (VK_EXT_memory_budget), and ORG's allocator by owner label, in place of DXVK's heap reports. The readings are
 * ORGModuleServices' (Memory/DeviceHeaps.h); this adds the graph host and the source switch.
 *
 * CS_ORG_VRAM_SOURCE=org selects it for the heaps of Vram::Current and for texture streaming's budget. DXVK's snapshot still lists
 * D3D11's resources while DXVK is loaded, and DXVK's own totals still go into the reconciliation. The default stays DXVK's reports,
 * except in native mode (CS_ORG_NATIVE=1), which has no DXVK and always reads BasicRHI.
 *
 * Without the render graph every call returns nothing.
 */
namespace Vram::Org
{
	/** @brief Whether CS_ORG_VRAM_SOURCE=org, or native mode: the heaps come from BasicRHI. Read once. */
	bool Selected();

	using Segment = org::services::memory::HeapSegment;
	using Heaps = org::services::memory::DeviceHeaps;
	using Owner = org::services::memory::AllocationOwner;

	/** @brief The device's two segment groups. Any thread. Both invalid without the render graph. */
	Heaps ReadHeaps();

	/** @brief Every owner label with live allocations; an empty label is ORG's own. Any thread. Empty without the render graph. */
	std::vector<Owner> ReadOwners();

	/** @brief The bytes of every allocation that asked for video memory and was placed in system memory. Any thread. */
	std::uint64_t SpilledBytes();

	/**
	 * @brief The owner path VRAM attribution files a label under. Labels are owner paths already ("Game/Textures/landscape", the
	 * same as DXVK's owner scopes give), so they map to the same categories; an empty label is "ORG/Allocator".
	 */
	std::string OwnerPath(std::string_view a_label);
}
