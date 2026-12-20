#pragma once

/**
 * @brief CS_TEST_MENU_UNDERLAY=1: a stand-in for a plugin that draws under a menu's movie, as Main Menu Video does. It hooks the
 * main menu's PostDisplay (vtable slot 6) through a stub in an executable page of its own, so the hook is in no module. Before it
 * calls the original, it draws a full-screen opaque magenta triangle on the engine's context, through stubs too, so ForeignDraws
 * takes the calls for another plugin's. The main menu's buttons and text must show over the magenta, as on plain D3D11.
 * Not in Release builds (CS_RELEASE_PROFILE).
 */
namespace Testing::MenuUnderlay
{
	/** @brief At plugin load, with the other test hooks: writes the hook when the switch is on. Not on VR. */
	void Install();
}
