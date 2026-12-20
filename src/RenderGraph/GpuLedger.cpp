#include "RenderGraph/GpuLedger.h"

#include "Utils/Switches.h"

#include <OpenRenderGraph/GpuMemoryLedger.h>
#include <OpenRenderGraph/Switches.h>

namespace RenderGraph
{
	void InstallGpuLedger()
	{
		static std::once_flag once;
		std::call_once(once, [] {
			// ORG reads its ORG_* switches through CS's, so values from the switches file and a test configuration reach it too.
			org::runtime::SetSwitchSource([](std::string_view a_name) { return Switches::Find(a_name); });
			if (const auto logDir = logger::log_directory())
				org::GpuMemoryLedger::SetReportDirectory(*logDir);
			org::GpuMemoryLedger::Install();
		});
	}
}
