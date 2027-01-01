#pragma once

// Core never includes Schedule/. The shell hands the schedule to Extensions::InstallFeatures.

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Api/Epochs.h"

#include <span>

namespace DCLF::Schedule
{
	/** @brief Every epoch, its shape, and its passes' keys in order. */
	std::span<const Api::EpochDef> Frame();
}
