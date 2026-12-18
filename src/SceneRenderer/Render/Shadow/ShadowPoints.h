#pragma once

// The frame points of the shadow view list: the game half lists the views after CS's caster selection, the render half notes them at
// BeforeShadowMaps.

namespace SceneRenderer::Draws
{
	/** @brief Game half, after the caster selection. Lists the shadow views in the order they are drawn. */
	void ListShadowViews();
	/** @brief Call at BeforeShadowMaps. */
	void NoteShadowRevisionInputs();
}
