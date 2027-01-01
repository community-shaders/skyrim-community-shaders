#pragma once

// Whether the world map hides the world.
//
// On the camera's way up the map hides category nodes of every loaded cell and of the worldspace's sky cell, and shows them again on
// its way back, before the picture fades in. Taking their objects out of the scene and back would leave the world missing after the map closed. So the scene keeps
// them, marked (kObjectMapHidden), and this one value hides them in every view: FrameGlobals::mapHidesWorld.
// Detours on the two engine functions set it. Every way out of the map runs the second one: the close, fast travel and a load.

#include <array>
#include <cstdint>

namespace SceneRenderer::MapScene
{
	// The children of a cell's cell3D that the map hides (the engine's table: SE 270856, AE 216535). Not hidden: the markers (1) and
	// the multibounds (5).
	inline constexpr std::array<std::uint16_t, 6> kHiddenCategories{ 0, 2, 3, 4, 6, 7 };

	/** @brief Main thread, PostPostLoad. */
	void Install();

	/** @brief Main thread. The world is hidden as of the last enter or leave. */
	bool HidesWorld();

	/**
	 * @brief Main thread. The loaded grid's centre and half extents, in which the distant land is lowered below the loaded land.
	 *
	 * The map empties the engine's range, and only the terrain's next update fills it again, frames after the world is shown. This keeps
	 * the world's range meanwhile, so the distant land does not stand in the loaded cells. The map's own rows take none (EvaluateTechnique).
	 */
	std::array<float, 4> HighDetailRange();
}
