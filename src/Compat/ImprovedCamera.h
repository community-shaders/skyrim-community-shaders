#pragma once

// Improved Camera SE (ImprovedCameraSE.dll) widens the player's character controller shape (its collision bumpers) once per controller,
// and tells a new controller from the old one only by its address. A load frees the player's controller and makes another, and the
// allocator often hands out the same address again. Then the plugin leaves the new controller's narrow shape alone, and the player
// slides off ledges the wide shape stands on, until the next load. Which address comes back depends on what else allocates
// during the load, so each render mode and each run can differ. This file keeps the player's last controllers referenced, so a new
// one never has an address the plugin knows.

namespace Compat::ImprovedCamera
{
	/** @brief Main thread, at kPostPostLoad, in every mode. Does nothing without the mod. */
	void Install();
}
