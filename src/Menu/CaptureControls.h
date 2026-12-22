#pragma once

/** @brief The diagnostic capture in the menu: its settings section, its hotkey and the link other pages show. Render thread. */
namespace CaptureControls
{
	/** @brief The section's body: the capture's button and length, how far it is, its last result and the AMD GPU capture. */
	void Draw();

	/** @brief A button that opens the section. */
	void DrawLink();

	/** @brief The hotkey: starts a capture at once, of the section's length and with the menu open or not. A capture that waits for the menu starts too. */
	void RequestNow();
}
