#include "Vram/Target.h"

#include "Utils/Switches.h"

namespace Vram
{
	org::services::memory::BudgetTarget& Target()
	{
		static org::services::memory::BudgetTarget target(Switches::Number("CS_VRAM_BUDGET_MIB"));
		return target;
	}
}
