#pragma once

/** @brief Frees ORG's allocator's empty blocks over the video memory target (Vram/Target.h), and drains the deferred free queue
*  (Native/FreeSlice.h) when its memory alone pushes use past the limit. */
namespace Vram::BlockTrim
{
	/** @brief After the host's seal. Render owner. */
	void AtFrameEnd();

	/** @brief The next AtFrameEnd checks the budget at once. Any thread. */
	void NotifyFocus(bool a_focused);
}
