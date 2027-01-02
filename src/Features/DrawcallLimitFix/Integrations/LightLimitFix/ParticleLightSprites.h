#pragma once

// Light Limit Fix's particle lights. An effect gives a light when its source texture has a config (Data\ParticleLights) and it is a soft,
// depth tested, additive sprite right under an NiBillboardNode. A coordinator component lists these sprites. The lane that makes a scene
// table copies their values out of it into a block, which the render thread reads. A sprite whose config culls it is held out of the
// drawn set and keeps its light.

#include "Features/DrawcallLimitFix/SceneRendererNames.h"

namespace SceneRenderer::Api
{
	class InstallContext;
}

namespace DCLF::Integrations::LightLimitFix::ParticleSprites
{
	void Install(Api::InstallContext& a_context);
}
