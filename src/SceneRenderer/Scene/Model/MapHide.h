#pragma once

// How the scene judges the nodes the world map hides (EngineAccess/Capture/MapScene.h).

#include <cstdint>

namespace SceneRenderer::MapHide
{
	/** @brief Whether a store numbered a_store came after the frame's map value was read, so the value may not know of it yet. */
	constexpr bool Ahead(std::uint64_t a_store, std::uint64_t a_valueRead) { return a_store >= a_valueRead; }

	/**
	 * @brief Whether a hidden node leaves its objects out of the scene. While the map hides the world, the value hides the objects of a
	 * node of the map's. A store ahead of the value waits for it: were it judged before, opening the map would drop the world.
	 */
	constexpr bool LeavesOut(bool a_mapNode, bool a_mapHidesWorld, bool a_ahead) { return !a_mapNode || (!a_mapHidesWorld && !a_ahead); }
}
