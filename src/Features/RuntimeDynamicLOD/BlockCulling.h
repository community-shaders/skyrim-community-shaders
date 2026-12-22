#pragma once

/**
 * @brief Skips object and terrain LOD that the last frames' depth shows is behind something.
 *
 * Capture() reduces a frame's opaque depth to a small image and copies it back without waiting for it. Hidden() then
 * tests a LOD shape's box in the view that depth was drawn with. A shape counts as hidden only where the whole box was on
 * screen and behind something at least a cell away, and the box is grown by what the camera's movement since can have
 * brought into view: nothing the player can see goes missing for a frame. Render thread only.
 */
namespace BlockCulling
{
	/** @brief Whether an object LOD shape, or a terrain LOD one with a_terrain, needn't be drawn in the main view. */
	bool Hidden(const RE::BSGeometry& a_shape, bool a_terrain);
	/** @brief Takes the main view's depth once its opaque passes are drawn. Does nothing in a view without LOD. */
	void Capture();
	/** @brief Drops the shader, so that it's compiled again. */
	void ClearShaderCache();
	/** @brief How many shapes the last frame tested and skipped, over all its passes. */
	std::pair<std::uint32_t, std::uint32_t> Counts();
}
