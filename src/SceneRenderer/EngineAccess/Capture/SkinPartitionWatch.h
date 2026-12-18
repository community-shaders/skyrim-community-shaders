#pragma once

// Watches skin partitions about to be replaced outside the engine's writers.
//
// RaceMenu's body and face morphs deep-copy a geometry's NiSkinPartition, write the morphed vertices into the copy, and store the
// copy straight into NiSkinInstance::skinPartition (skee's NIOVTaskUpdateSkinPartition::Run), always on the main thread: at once,
// or in an SKSE task later. No engine writer runs and skee sends no event. A detour on CreateDeepCopy names each copy and its source.
// While a copy is watched, FrameValues keeps every item holding its source due, moving or not, so a morphed corpse or mannequin
// draws its new shape. The sampling job only names those items (NoteHolder); it never reads their skins. The main thread reads them
// at its frame start (CheckHolders), where skee's stores have run and none can run beside it, and captures a geometry again when its
// partition moved. Each copy is stored into one skin instance at most, so its watch ends at an event, not after a time:
// - a capture records the copy: the store was seen and the geometry holding it captured again, or a clone holding it attached;
// - the copy is destroyed: skee dropped it, or the next slider step replaced it.
// A copy of a watched copy keeps its source's sources, so a slider drag faster than the captures still checks the planned partition.
// Every live copy is also known as a copy (IsCopy) until it is destroyed: the captures use that to tell RaceMenu's morphed partitions.

#include <cstdint>
#include <vector>

namespace RE
{
	class BSGeometry;
}

namespace SceneRenderer::SkinPartitionWatch
{
	/** @brief Installs the CreateDeepCopy detour and the partition destructor hook at PostPostLoad. */
	void Install();

	/** @brief Any thread. Whether any copy is watched. One relaxed load. */
	bool Any();

	/** @brief The FrameValues producer. The sources of the watched copies, never dereferenced. */
	void Collect(std::vector<const void*>& a_out);

	/** @brief Any thread. Whether a_partition is a live CreateDeepCopy result: a partition RaceMenu morphed, or one sharing it. */
	bool IsCopy(const void* a_partition);

	/**
	 * @brief The FrameValues sampling job. a_geometry holds the source a_planned of a watched copy. The geometry is held until the main
	 * thread's next CheckHolders, which reads its skin. The caller reads nothing of it.
	 */
	void NoteHolder(const RE::BSGeometry* a_geometry, const void* a_planned);

	/**
	 * @brief Main thread, at the frame values' input point. Reads the partition of each geometry NoteHolder named and captures the
	 * geometry again when it differs from the planned one, once per new partition. skee stores partitions only on the main thread, so
	 * no store runs beside these reads. On any other thread it does nothing and the holders wait.
	 */
	void CheckHolders();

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
