#pragma once

/** @brief The diagnostic capture in the menu. Render thread. */
namespace CaptureControls
{
	/** @brief The section's body. */
	void Draw();

	/** @brief A button that opens the section. */
	void DrawLink();

	/** @brief The hotkey: starts a capture at once, menu open or not. One that waits for the menu starts too. */
	void RequestNow();
}
