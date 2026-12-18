#pragma once

// Shadows/Local: the local shadow lights' views and the focus views, drawn by the shadow epoch.
// Registers the Spot, Point and Focus shadow sources, which record views into boards that Core reads through the sources' camera.
// Core keeps the shadow engine's scene side: commit, captures, camera math, caster phases and candidates.
// Features/LocalLights owns the light selection. Included by the feature's sources only.

#include "SceneRenderer/Api/Feature.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

namespace DCLF::Features::Shadows::Local
{
	Api::Feature Feature();
}
