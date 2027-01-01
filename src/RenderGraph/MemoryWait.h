#pragma once

#include <OpenRenderGraph/MemoryGate.h>

/**
 * @brief The wait for memory the device refused (org::memory::WithMemory). Travel fills the memory for moments, while the GPU still uses
 * the old place's textures. A loading or preparation thread waits until frames freed enough, and meanwhile the video memory target
 * (Vram/Target.h) is under the use, so texture streaming gives memory up. The render thread never waits.
 */
namespace RenderGraph
{
	/** @brief CanDoWithout draws something else for now, Must ends the game. */
	using MemoryNeed = org::memory::Need;
	using org::memory::WithMemory;

	/** @brief Tells ORG's gate which threads may wait, who gives memory up, and what is free. */
	void InstallMemoryGate();
}
