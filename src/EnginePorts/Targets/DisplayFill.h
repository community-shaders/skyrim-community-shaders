#pragma once

#include "RenderGraph/Frame/Variables.h"
#include "RenderGraph/FrameAnchors.h"

#include <cstdint>
#include <string_view>

/**
 * @brief The copies of kMAIN and the main depth into the display pair, for a world at the display size. Render owner.
 *
 * A frame leaves out the colour copy when refraction draws from kMAIN straight into DisplayColour (ColourDrawn). The passes after the upscale
 * read the main depth itself (SceneDepth) and the menus clear DisplayDepth before they use it, so each version of DisplayDepth takes only one
 * copy, for the menus' stencil-only clears to find a texture that was written.
 */
namespace RenderGraph::Engine::Targets::DisplayFill
{
	/** @brief a_values are Frame::Inputs or the adopted revision. */
	template <class Values>
	bool WorldAtDisplaySize(const Values& a_values)
	{
		return Frame::Vars::WorldSize(a_values) == a_values.Get(Frame::Vars::DisplaySize());
	}

	/** @brief Without Upscaling: declares the client that takes both copies. Once, at setup. */
	void Declare();

	/** @brief The scene's depth for the post passes after the upscale: the main depth itself, or DisplayDepth when the world is smaller. */
	FrameAnchors::Texture SceneDepth(bool a_worldAtDisplaySize);

	/** @brief Adds the copies to the client a_id at the Upscale anchor, whose commit must call Commit. a_colour is false when it fills the colour itself. */
	void Add(FrameAnchors::ClientDesc& a_client, std::string_view a_id, std::int32_t a_order, bool a_colour);

	/** @brief In the client's commit: leaves the depth copy out once DisplayDepth's version took one. */
	void Commit();

	/** @brief The frame draws DisplayColour from kMAIN itself. */
	void ColourDrawn();
}
