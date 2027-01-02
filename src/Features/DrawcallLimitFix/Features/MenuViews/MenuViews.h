#pragma once

// MenuViews: CS draws the menu scenes in place of the engine's
// renders: UI3DSceneManager::Render's models and the local map. The race menu and world map are the main world render with
// another camera, which DCLF's main view already draws.

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Api/Feature.h"

#include <cstdint>
#include <string>

namespace DCLF::Features::MenuViews
{
	Api::Feature Feature();

	/**
	 * @brief The main pass's membrane group (AE 106587, after the opaque pass and the deferred composite, before the water): the membrane
	 * passes of the shapes with effect data, computed as the menu scenes' membranes are, into kMAIN with its depth
	 * (MenuScenesMembranes.cpp). Render thread, at Deferred::WorldOpaqueEnd's end. A membrane CS cannot compute is left out and logged once
	 * by reason.
	 */
	void DrawWorldMembranes();

	/**
	 * @brief The engine's groups 11 and 12 (AE 106584, after the water) but their hosts: the holes of every block-out texture, then
	 * those textures' membranes. The forward epoch that follows draws the hosts first (kLaneBlockOutHost). Render thread.
	 */
	void DrawWorldBlockOut();
}
