#pragma once

// Actors: the geometry under an actor's 3D and the actor techniques (skin, faces, hair, eyes), drawn by DCLF.
// The feature also owns the actor-owned entry class, the actors' engine events (SetAlpha fades and move
// writers) and the animation stamp from DCLF's shadow views (ActorRate.cpp).
// Features/Skins decides which skinned geometry DCLF draws. Core keeps the bone palette path.
// See dclf-architecture.md, "Trees and actors".

#include "SceneRenderer/Api/Feature.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

namespace DCLF::Features::Shadows::Sun
{
	struct SunFrame;
}

namespace DCLF::Features::Actors
{
	Api::Feature Feature();
	void InstallEngineEvents();
	// Must run at install, before the early hooks fire.
	void NeedFadeAmounts(Api::InstallContext& a_context);
	void RegisterActorRate(Api::InstallContext& a_context);
	/**
	 * @brief Native, render thread: a render's sun board refitted to its drawn camera (Native::RefitSun). The next update's animation
	 * stamp also counts an actor in its cascades as in a shadow view, so the views a render drew decide, with the engine's one-update lag.
	 */
	void PostDrawnSun(const Shadows::Sun::SunFrame& a_board);
}
