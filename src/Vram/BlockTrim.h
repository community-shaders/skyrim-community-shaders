#pragma once

#include <cstdint>

/**
 * @brief CS's instance of ORGModuleServices' empty-block trim (Memory/BlockTrim.h) on the shared video memory target
 * (Vram/Target.h). Over the target, it frees ORG's allocator's empty blocks; the deferred free queue (Native/FreeSlice.h) learns
 * the budget at each check and is drained when its memory alone pushes use past the limit.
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
