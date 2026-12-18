#pragma once

// Shadows/Sun: the sun's shadow views, drawn by the shadow epoch. Registers the Sun source, whose cascades and full-frustum planes the
// caster selection records into a board (SunViews.h). Included by the feature's sources only.

#include "SceneRenderer/Api/Feature.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

namespace DCLF::Features::Shadows::Sun
{
	Api::Feature Feature();
}
