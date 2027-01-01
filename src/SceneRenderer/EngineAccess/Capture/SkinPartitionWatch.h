#pragma once

// Watches skin partitions about to be replaced outside the engine's writers.
//
// RaceMenu's body and face morphs deep-copy a geometry's NiSkinPartition, write the morphed vertices into the copy and store it straight
// into NiSkinInstance::skinPartition (skee's NIOVTaskUpdateSkinPartition::Run), always on the main thread: at once, or in an SKSE task
// later. No engine writer runs and skee sends no event. A detour on CreateDeepCopy names each copy and its source. While a copy is
// watched, FrameValues keeps every item holding its source due, moving or not, so a morphed corpse or mannequin draws its new shape. The
// sampling hands those geometries to MeshReleaseWatch, whose check on the main thread captures the changed ones again.
// Each copy is stored into one skin instance at most, so its watch ends at an event, not after a time:
// - a capture records the copy: the geometry holding it was captured again, or a clone holding it attached;
// - the copy is destroyed: skee dropped it, or the next slider step replaced it.
// A copy of a watched copy keeps its source's sources, so a slider drag faster than the captures still checks the planned partition.

#include <cstdint>
#include <vector>

namespace SceneRenderer::SkinPartitionWatch
{
	/** @brief Installs the CreateDeepCopy detour and the partition destructor hook at PostPostLoad. */
	void Install();

	/** @brief Any thread. One relaxed load. */
	bool Any();

	/** @brief The FrameValues producer. The watched copies' sources, never dereferenced. */
	void Collect(std::vector<const void*>& a_out);

	/** @brief Any thread. Whether a_partition is a live CreateDeepCopy result: a partition RaceMenu morphed, or one sharing it. */
	bool IsCopy(const void* a_partition);

	/** @brief Inside a write hook: a capture that found a_partition in a skin instance goes to the mirror, which ends a copy's watch. */
	void Captured(const void* a_partition);
}
