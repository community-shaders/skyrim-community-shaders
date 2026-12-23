#pragma once

// Light Limit Fix's particle lights: the effect sprites that give one, and their values as of each sampling job's scene table.
// An effect gives a light when its source texture has a config (Data\ParticleLights) and it is a soft, depth tested, additive sprite
// right under an NiBillboardNode. The effect's property record says whether the texture has one (kEffectParticleLight), and a
// coordinator component lists the sprites in the scene. For each table the main thread cuts, the lane that makes it copies
// the sprites' values out of it into one block, which the render thread reads. No reader touches engine memory.
// The component also keeps the sprites whose config culls them out of the drawn set, while they stay residents and keep their light.

#include "Features/DrawcallLimitFix/SceneRendererNames.h"

namespace SceneRenderer::Api
{
	class InstallContext;
}

namespace DCLF::Integrations::LightLimitFix::ParticleSprites
{
	/** @brief The integration's install. It becomes Light Limit Fix's source of sprite lights (LLFSprites::SetSource). */
	void Install(Api::InstallContext& a_context);
}
