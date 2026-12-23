#pragma once

#include <cstdint>
#include <string>

/**
 * @brief The test command "localmapplugin": a minimap plugin that calls LocalMapRenderer::Render from HUDMenu::PreDisplay and reads the
 * map and the scene's depth back on the engine's device.
 *
 * It asks for one map and waits for it, so a request that gets lost fails the run. Then it asks in each HUD display. In every game
 * update it draws samples of the engine's main depth, and of the map once there is one, into a texture of its own. The depth must stay
 * the one it read before the first map: the map must not be drawn into the scene's depth. The camera must stand still.
 * Native modes only. Not in Release builds (CS_RELEASE_PROFILE).
 */
namespace Testing::ForeignLocalMap
{
	/** @brief Main thread: asks for one map, and once it is drawn for one in each of the next a_maps HUD displays. */
	void Start(std::uint32_t a_maps);

	/** @brief Main thread, each game update (Testing::OnGameUpdate): the plugin's draws and the reads that arrived. */
	void OnGameUpdate();

	/** @brief Logs what was read and what a map cost. False with a_error when a map was not drawn or is empty, or the depth was not the scene's. */
	bool Check(std::string& a_error);
}
