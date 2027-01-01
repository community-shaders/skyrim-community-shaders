#pragma once

namespace Compat
{
	/** @brief How the local map is drawn. The default is the game's own map. ISLocalMap.hlsl draws it. */
	struct LocalMapLook
	{
		bool colour = false;      // the scene's colours, not black and white
		bool round = false;       // faded to a circle, not to the target's edges
		float minOpacity = 0.0f;  // the lowest opacity, before the fog of war and the fade

		// Local Map Enhanced's map: opaque wherever the scene has something, with dark outlines and colour filters. The values above
		// don't apply to it.
		bool enhanced = false;
		float brightness = 1.0f;
		float saturation = 1.0f;  // 0 is grey, over 1 is stronger than the scene
		float warmth = 0.0f;      // -1 cold to 1 warm
		float paper = 0.0f;       // 0 to 1: how much of a brown ink and paper tone replaces the colour
		float outline = 0.0f;     // 0 to 1: how dark the outlines are

		bool operator==(const LocalMapLook&) const = default;
	};
}
