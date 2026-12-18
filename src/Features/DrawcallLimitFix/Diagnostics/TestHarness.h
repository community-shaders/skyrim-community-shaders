#pragma once

#include "Features/DrawcallLimitFix/SceneRendererNames.h"

namespace DCLF
{
	/** @brief Registers DCLF's test commands, waits and exit report with the test runner. Main thread, PostPostLoad, once DCLF installed. */
	void RegisterTestCommands();
}
