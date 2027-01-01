#pragma once

// Improved Camera SE widens the player's character controller shape (its collision bumpers) once per controller, and tells a new
// controller from the old one only by its address. After a load the allocator often hands out the same address again. Then the plugin
// leaves the new controller's narrow shape alone, and the player slides off ledges the wide shape stands on, until the next load. This
// file keeps the player's last controllers referenced, so a new one never has an address the plugin knows.
//
// It also makes the engine call the plugin sets the camera's near distance in, which CS doesn't need for itself.
//
// The plugin's hook in HUDMenu::PostDisplay builds the bumpers, which swaps the player's shape, so no Havok step may run beside it.

namespace Compat::ImprovedCamera
{
	/** @brief Main thread, at kPostPostLoad. Does nothing without the mod. */
	void Install();

	/** @brief Main thread, at kDataLoaded, with the simulation lane. Does nothing without the mod. */
	void HoldHavokStep();
}
