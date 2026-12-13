#pragma once

// MenuViews (graph mode; docs/development/engine/menus.md): CS draws the menu scenes in place of the engine's
// renders: UI3DSceneManager::Render's models and the local map. The race menu and world map are the main world render with
// another camera, which DCLF's main view already draws.

#include "Features/DrawcallLimitFix/Api/Feature.h"

#include <cstdint>
#include <string>

namespace DCLF::Features::MenuViews
{
	Api::Feature Feature();

	/** @brief Whether CS draws a light scheme's menu scene (MenuScenesNative.cpp). */
	bool NativeOwns(std::int32_t a_scheme);

	/** @brief Whether the world's membrane passes are the family's: graph mode, unless CS_DCLF_WORLD_MEMBRANES is 0. */
	bool WorldMembranesEnabled();
	/** @brief The world's membrane passes at the main pass's membrane group (MenuScenesNative.cpp, RenderWorldMembranes). Render thread. */
	void DrawWorldMembranes();
}
