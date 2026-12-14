#pragma once

#include <cstdint>

/**
 * @brief Gives ORG's allocator's empty blocks back to the driver when the process is over its video memory target.
 *
 * The allocator frees a block that empties only when a second one is already empty, or when the budget is exceeded at that
 * moment. Each pool keeps one empty block in reserve, and nothing looks at the empty blocks again when the budget falls later
 * (another application takes video memory while the game runs in the background). Once a second, and at once when the game
 * window gets the focus back, this reads the budget again; while use is over the shared target (Vram/Target.h), or system memory
 * at 90% of its own budget, it frees every empty block of that kind, the reserve blocks included. An empty block holds no allocation, so nothing the GPU
 * uses goes. Nothing moves: free space inside blocks that still hold allocations is the mover's (org::relocation::Mover).
 */
namespace Vram::BlockTrim
{
	/** @brief The frame's end, after the host's seal. Render owner. Does nothing without the render graph. */
	void AtFrameEnd();

	/** @brief The game window got the focus (true) or lost it. The next AtFrameEnd checks the budget at once. Any thread. */
	void NotifyFocus(bool a_focused);

	/**
	 * @brief For tests: caps the video memory budget at a_mib MiB (0 removes the cap), for the shared target and for ORG's
	 * allocator, which places windows in system memory past it. Checked at the next frame's end. Any thread.
	 */
	void SetTestBudgetLimit(std::uint64_t a_mib);

	/** @brief Logs the allocator's blocks per segment group: used, free, empty and the largest free range. Any thread. */
	void LogCensus(const char* a_why);
}
