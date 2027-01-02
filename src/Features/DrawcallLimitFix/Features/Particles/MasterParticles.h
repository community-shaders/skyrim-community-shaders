#pragma once

// Master particle systems: torches, candles and street mist. The particle manager holds each BSMasterParticleSystem in its child array without
// being its parent. DCLF holds them by key alone, because the engine removes a master once its reference count drops below 3 and a DCLF
// reference would leak it. Their lifetime comes from events: AttachChild, removal by the manager's update (AE 76601, hooked here), the world
// reset's remove-all (AE 36601 +0x584), and DetachChild overrides.

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Api/Feature.h"

namespace DCLF::Features::Particles::MasterParticles
{
	/** @brief Main thread. */
	void Preflight();

	/** @brief Main thread, at install. */
	void Install(Api::InstallContext& a_context);
}
