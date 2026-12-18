#pragma once

// Billboards: geometry under NiBillboardNodes, at any depth and with any shader. Core turns its placement rows to the camera each
// render draws with (SceneRenderer/Gpu/PlacementRows/BillboardRow.h). Particle systems under billboard nodes go through DCLF's particle path.
// See dclf-architecture.md, "Billboards and aligned particles".

#include "SceneRenderer/Api/Feature.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

namespace DCLF::Features::Billboards
{
	Api::Feature Feature();
}
