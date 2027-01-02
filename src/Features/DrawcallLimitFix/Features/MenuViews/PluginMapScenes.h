#pragma once

/**
 * @brief Local map scenes another plugin submits by itself, as a minimap that has its own copy of LocalMapRenderer::Render does: it culls
 * the cells into its renderer's accumulator, clears kLOCAL_MAP_SWAP and the main depth, submits the accumulator, submits the fog of war
 * after it, and runs ISLocalMap into kLOCAL_MAP. The engine's draws are dropped, so CS takes the scene as a call of
 * LocalMapRenderer::Render (Scenes::Native::RequestLocalMap) and leaves out the plugin's steps.
 */
namespace DCLF::Features::MenuViews::PluginMapScenes
{
	/** @brief Install time: the engine's local map renderers are recorded as they are made, and the plugins' submits are checked against them. */
	void Install();
}
