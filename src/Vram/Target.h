#pragma once

#include <ORGModuleServices/Memory/BudgetTarget.h>

/**
 * @brief The one video memory target: how much of the driver's budget this process uses at most (ORGModuleServices'
 * Memory/BudgetTarget.h).
 *
 * VRAM Budget's threshold sets it. Cell unloading (Features/VRAMBudget), texture streaming (TextureStreaming/Streamer), the
 * empty-block trim (Vram/BlockTrim), the mover on ORG's shared blocks (RenderGraphRuntimeFrame.cpp) and DXVK's defragmentation all
 * read it here. Without VRAM Budget (off, or not installed) it stays at BudgetTarget::kDefaultPercent, its setting's default too.
 * Releasing() is the memory that unloading cells is about to free; PendingFrees() is what waits in BasicRHI's deferred free queue
 * (Native/FreeSlice.h). CS_VRAM_BUDGET_MIB sets a test budget from the start.
 */
namespace Vram
{
	/** @brief The process's target. Any thread. */
	org::services::memory::BudgetTarget& Target();
}
