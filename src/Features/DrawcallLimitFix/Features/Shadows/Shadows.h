#pragma once

// The game's shadow lights: the hook on the engine's selection of them, the Sun, Spot, Point and Focus shadow sources, whose views the
// selection records into boards, the sun shadow's light record, and the shadow epoch's passes, which draw the views and the occlusion maps.
// Features/LocalLights owns the selection of the local lights.

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Api/Feature.h"

namespace DCLF::Features::Shadows
{
	Api::Feature Feature();
}
