#pragma once

// Improved Camera, an SKSE plugin.

#include "SceneRenderer/Api/Feature.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

namespace DCLF::Integrations::ImprovedCamera
{
	/** @brief The integration: the player's first-person pose as a late pose. */
	Api::Feature Integration();
}
