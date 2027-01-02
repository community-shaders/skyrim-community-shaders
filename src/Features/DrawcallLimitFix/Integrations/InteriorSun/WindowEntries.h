#pragma once

// Interior Sun's window entry maps, one per sun cascade, which Lighting reads in the colour pass (Common/WindowShadow.hlsli). Before the
// cascades' casters, one pass draws the panes into each map with its cascade's view block and another sets the cascade's depth from the
// map, so the casters only add shadow where a window is open. After the casters, a third closes the detected openings that have none
// behind them (Openings.h). Outside an interior with the sun and panes the maps are one texel.

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "Features/InteriorSunWindowEntries.h"
#include "SceneRenderer/Api/Feature.h"

namespace DCLF::Integrations::InteriorSun::WindowEntries
{
	/** @brief Render thread. Whether this frame's shadow commit drew the entry maps. */
	bool DrewThisFrame();

	/** @brief In every install, since the schedule names the passes. None is made without Interior Sun (PassDef::present). */
	void RegisterPasses(Api::InstallContext& a_context);
	/** @brief Only with Interior Sun. */
	void Install(Api::InstallContext& a_context);
}
