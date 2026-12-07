#pragma once

// Watches skin partitions about to be replaced outside the engine's writers.
//
// RaceMenu's body and face morphs deep-copy a geometry's NiSkinPartition, write the morphed vertices into the copy, and store the
// copy straight into NiSkinInstance::skinPartition (skee's NIOVTaskUpdateSkinPartition::Run), at once on the main thread or in an
// SKSE task later. No engine writer runs and skee sends no event. A detour on CreateDeepCopy names each copy and its source. While a
// copy is watched, FrameValues checks every item holding its source, moving or not, so a morphed corpse or mannequin draws its new
// shape. Each copy is stored into one skin instance at most, so its watch ends at an event, not after a time:
// - a capture records the copy: the store was seen and the geometry holding it captured again, or a clone holding it attached;
// - the copy is destroyed: skee dropped it, or the next slider step replaced it.
// A copy of a watched copy keeps its source's sources, so a slider drag faster than the captures still checks the planned partition.

#include <cstdint>
#include <vector>

namespace DCLF::SkinPartitionWatch
{
	/** @brief Installs the CreateDeepCopy detour and the partition destructor hook at PostPostLoad. */
	void Install();

	/** @brief Any thread. Whether any copy is watched. One relaxed load. */
	bool Any();

	/** @brief The FrameValues producer. The sources of the watched copies, never dereferenced. */
	void Collect(std::vector<const void*>& a_out);

	/** @brief A capture recorded a_partition in a skin instance, inside a write hook: a watched copy stored and seen ends its watch. */
	void Captured(const void* a_partition);

	/** @brief Copies seen since start, how their watches ended, and the copies watched now. */
	struct Counts
	{
		std::uint64_t copies = 0;
		std::uint64_t captured = 0;
		std::uint64_t freed = 0;
		std::uint32_t watched = 0;
	};
	Counts GetCounts();
}
