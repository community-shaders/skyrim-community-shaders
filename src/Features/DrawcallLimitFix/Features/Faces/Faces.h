#pragma once

// NPC faces and the dynamic shapes under any other node, such as RaceMenu's overlays. The engine's own writer publishes the
// positions. No draw reads positions from the shape itself.

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Api/Feature.h"

namespace DCLF::Features::Faces
{
	Api::Feature Feature();
	void RegisterShapes(Api::InstallContext& a_context);
	// After the component.
	void RegisterPositions(Api::InstallContext& a_context);
}
