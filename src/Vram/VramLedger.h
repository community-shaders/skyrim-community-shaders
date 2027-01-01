#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include <Render/FrameGraphSnapshot.h>

/** @brief VRAM attribution: every byte of the process's device memory by owner path, reconciled against what the driver reports per heap, so
*  that unclaimed memory shows up as a residual. */
namespace Vram
{
	struct Row
	{
		std::string name;
		std::string owner;  // '/' nests: "CS/ScreenSpaceGI"
		std::string type;   // "Texture", "Buffer"
		std::string source;
		std::string category;  // the widget's category view
		std::string detail;
		std::uint64_t bytes = 0;
		std::uint64_t uid = 0;    // ORG resource ID
		std::uint32_t flags = 0;  // org::ui::MemoryRowFlags
		bool deviceLocal = true;
	};

	struct Heap
	{
		std::uint32_t index = 0;
		bool deviceLocal = false;
		std::uint64_t size = 0;
		std::uint64_t usage = 0;  // process-wide
		std::uint64_t budget = 0;
		std::uint64_t attributed = 0;
		bool usageAtBudget = false;  // AMD clamps it there: the real usage may be higher
	};

	struct Snapshot
	{
		std::vector<Row> rows;
		// The rest of the video memory the driver reports: free space in blocks, unclaimed allocations, and what the driver and others keep.
		std::vector<Row> rest;
		std::vector<Heap> heaps;
		std::vector<org::ui::MemoryReconciliationRow> reconciliation;  // device-local heaps
	};

	/** @brief The memory now, by thousands of rows, so not for every frame. Empty without the render graph. Render thread. */
	Snapshot Current();

	/** @brief The snapshot, plus what keeps memory alive: every engine texture with its age and holder counts, and the replaced graph
	*  versions something still holds. Render thread. */
	std::string JsonText();

	/** @brief Writes CommunityShaders-VRAM-<ms>.json under a_directory. Empty on failure. Render thread. */
	std::filesystem::path WriteJson(const std::filesystem::path& a_directory);

	/** @brief The process's device-local usage as the driver reports it. 0 when unknown. Any thread. */
	std::uint64_t DeviceLocalUsage();
}
