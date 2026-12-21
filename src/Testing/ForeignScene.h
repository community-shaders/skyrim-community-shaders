#pragma once

#include <cstdint>
#include <string>

/**
 * @brief The test command "foreignscene": a scene another plugin renders through the engine on the game thread, as a minimap plugin does it.
 *
 * It has a local map of its own and hooks HUDMenu::PreDisplay, which the game thread calls before the world. There it culls the loaded
 * cells into the local map's accumulator and submits it (Renderer::SubmitAccumulator). In native mode the render thread draws the world
 * at the same time, and the engine's pre-resolve, which holds CS's main pass call sites, runs for the plugin's scene.
 * Not in Release builds (CS_RELEASE_PROFILE).
 */
namespace Testing::ForeignScene
{
	/** @brief Main thread: renders the scene in each of the next a_displays HUD displays. */
	void Start(std::uint32_t a_displays);

	/** @brief Main thread, each game update (Testing::OnGameUpdate): keeps the HUD among the menus whose PreDisplay the game calls. */
	void OnGameUpdate();

	/** @brief Logs the scenes rendered. False with a_error when none was. */
	bool Check(std::string& a_error);
}
