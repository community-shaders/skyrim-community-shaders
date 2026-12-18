#pragma once

#include "Features/DrawcallLimitFix/SceneRendererNames.h"

// Diagnostics' install, and the areas' installs it calls in this order. Each area subscribes the observers its switches ask for.

namespace DCLF::Diagnostics
{
	/** @brief Registers the observers this run's switches ask for and installs their engine hooks. PostPostLoad, before DCLF's threads start. */
	void Install();

	/** @brief The report lines and captures Core hands work to (SceneRenderer/Observe/ReportEvents.h). Always, whatever the switches. */
	void InstallReports();
	void InstallEngine();
	void InstallScene();
	void InstallDraws();
}
