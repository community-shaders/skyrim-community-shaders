#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

/**
 * @brief VRAM attribution: every byte of the process's device memory, by owner.
 *
 * Merges DXVK's snapshot of its live buffers and images (Vram/DxvkMemory.h) with the render graph's tracked resources (and, with
 * CS_ORG_VRAM_SOURCE=org, BasicRHI's heaps and ORG's allocator by owner label: Vram/OrgMemory.h), attributes
 * each to an owner path ("CS/ScreenSpaceGI", "Game/RenderTarget/kMAIN", "DXVK/Staging buffer", "ORG/Alias pools"), and reconciles
 * the sum against what the driver reports per heap, so that memory nothing claims shows up as an explicit residual rather than
 * as a gap.
 */
namespace Vram
{
	enum RowFlags : std::uint32_t
	{
		kRowAliased = 1u << 0,       // placed in an aliasing pool, whose own row counts the bytes
		kRowNotCounted = 1u << 1,    // shown, but counted elsewhere: left out of totals
		kRowImported = 1u << 2,      // memory another allocator owns
		kRowUnattributed = 1u << 3,  // no owner
		kRowInternal = 1u << 4,      // the runtime's own (DXVK's internal resources, ORG's alias pools)
	};

	struct Row
	{
		std::string name;
		std::string owner;     // '/' nests: "CS/ScreenSpaceGI"
		std::string type;      // "Texture", "Buffer"
		std::string source;    // "D3D11", "DXVK", "ORG"
		std::string category;  // "<source>/<type>", the widget's category view
		std::string detail;    // extent and format, for the list
		std::string callsite;  // debug mode: where it was created
		std::uint64_t bytes = 0;
		std::uint64_t uid = 0;  // DXVK cookie or ORG resource ID
		std::uint32_t flags = 0;
		std::uint32_t idleFrames = 0;  // DXVK resources: frames presented since a command list last used it
		bool deviceLocal = true;
		std::uint32_t heapIndex = ~0u;  // Vulkan heap, ~0u where unknown (ORG)
	};

	struct Heap
	{
		std::uint32_t index = 0;
		bool deviceLocal = false;
		bool hasBudget = false;
		std::uint64_t size = 0;
		std::uint64_t usage = 0;  // process-wide (VK_EXT_memory_budget)
		std::uint64_t budget = 0;
		std::uint64_t dxvkAllocated = 0;
		std::uint64_t dxvkUsed = 0;
		std::uint64_t dxvkCache = 0;
		std::uint64_t dxvkOrgRetired = 0;
		std::uint64_t attributed = 0;  // rows' bytes in this heap (ORG's device rows go to the largest device-local heap)
		bool usageAtBudget = false;    // the driver reports the usage at the budget (AMD's clamp): the real usage may be higher
	};

	enum class Kind : std::uint8_t
	{
		Total,
		Attributed,
		Residual,
		Opaque
	};

	struct Line
	{
		std::string label;
		std::uint64_t bytes = 0;
		Kind kind = Kind::Attributed;
		int depth = 0;
		std::string note;
	};

	struct Snapshot
	{
		std::vector<Row> rows;
		std::vector<Heap> heaps;
		std::vector<Line> reconciliation;  // device-local heaps, from driver usage down to resources
		std::vector<Line> nonLocalReconciliation;  // the other heaps (system memory the GPU maps), the same way
		std::uint64_t dxvkSerial = 0;      // 0: no DXVK snapshot (native D3D11, or none completed yet)
		bool hasDxvk = false;
		bool hasOrg = false;
		bool debug = false;  // CS_VRAM_DEBUG: creation call sites and ORG's allocation ledger
		bool orgSource = false;  // CS_ORG_VRAM_SOURCE=org: heaps from BasicRHI (0 video memory, 1 system memory) and ORG's allocator by owner
	};

	/**
	 * @brief The latest snapshot, refreshed when older than a_maxAgeSeconds (DXVK's part lags a request by its CS thread's
	 * turnaround). Render thread: a refresh labels the game's render targets (TagGameRenderTargets), which it recreates.
	 */
	Snapshot Current(double a_maxAgeSeconds = 0.5);

	/**
	 * @brief Labels the game's render targets, depth stencils, cubemaps, 3D targets and swap chain back buffer: owner
	 * "Game/<kind>/<slot>", and the slot's name where the texture has none. Render thread.
	 * @param a_overwrite Replace the owner a creation scope gave (right after the game creates them, before CS's setup replaces
	 * any); otherwise only unowned textures take it, so CS's replacements keep their feature's.
	 */
	void TagGameRenderTargets(bool a_overwrite);

	/**
	 * @brief Writes the snapshot as JSON under a_directory, named a_fileName, or a stamped CommunityShaders-VRAM-<ms>.json when
	 * a_fileName is empty. Returns the file, empty on failure. Render thread.
	 *
	 * Beside the rows, heaps and reconciliation it lists what keeps memory alive: every engine texture in graph mode with its age
	 * and holder counts (joined to its ORG rows by uid, so a texture with retired backings shows more than one), a histogram of
	 * those counts (the usual count is the mode's; the rest are held by something more), and the replaced graph versions that
	 * something still holds. DXVK's rows come from its last completed snapshot: call RequestDxvkSnapshot and wait for
	 * DxvkSnapshotSerial to move first for a current one.
	 */
	std::filesystem::path WriteJson(const std::filesystem::path& a_directory, std::string_view a_fileName = {});

	/**
	 * @brief The process's device-local usage as the driver reports it, from the same heaps Current reads. Without Vulkan heaps
	 * (plain D3D11) the kernel's figure for the adapter the process uses most. 0 when unknown. Any thread.
	 */
	std::uint64_t DeviceLocalUsage();
}
