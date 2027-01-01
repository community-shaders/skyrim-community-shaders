#pragma once

#include <ORGModuleServices/Memory/BudgetTarget.h>

/**
* @brief The one video memory target: how much of the driver's budget this process uses at most. VRAM Budget's threshold sets it, else it
* is BudgetTarget::kDefaultPercent. PendingFrees() is what waits in BasicRHI's deferred free queue. CS_VRAM_BUDGET_MIB sets a test budget
* from the start.
*/
namespace Vram
{
	/** @brief Any thread. */
	org::services::memory::BudgetTarget& Target();
}
