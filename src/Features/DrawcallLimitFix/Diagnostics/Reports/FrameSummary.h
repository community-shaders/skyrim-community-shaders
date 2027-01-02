#pragma once

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include <string>
#include <vector>

namespace DCLF::Reports
{
	/** @brief The lines of the menu's "This frame" panel, which the diagnostic capture writes too. Resets no counter. Render thread. */
	std::vector<std::string> FrameSummary();
}
