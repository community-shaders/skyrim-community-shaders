#include "RenderGraph/GraphSwitches.h"

#include "Utils/Switches.h"

#include <OpenRenderGraph/GpuLedger.h>
#include <OpenRenderGraph/Switches.h>

namespace RenderGraph
{
	void InstallGraphSwitches()
	{
		static std::once_flag once;
		std::call_once(once, [] {
			// ORG reads its ORG_* switches through CS's, so what Release builds ignore and what SetForCS set hold for it too.
			org::runtime::SetSwitchSource([](std::string_view a_name) { return Switches::Find(a_name); });
			if constexpr (org::gpu_ledger::kBuilt)
				org::gpu_ledger::Install(logger::log_directory().value_or(std::filesystem::path{}));
		});
	}
}
