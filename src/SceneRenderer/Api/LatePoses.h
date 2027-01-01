#pragma once

// A scene graph whose parts a plugin hides after the shadow maps by shrinking nodes, as Improved Camera hides the first-person head and
// arms. The plugin restores the scale by the next frame's start. DCLF looks for a node far smaller than its parent at the game half's end,
// and the next frame's producer applies the shrink to a second copy of the placement and palette rows, which epochs from the depth commit
// on read when the frame's own check confirms the hide. A hide that starts shows one frame late.

namespace SceneRenderer::Api
{
	/**
	 * @brief The graph's root, or null unless the plugin may hide parts now. Game thread, at the game half's start and end.
	 * Integrations/ImprovedCamera defines it.
	 */
	const void* LatePoseRoot();

	/** @brief Whether such a plugin is loaded. Without one the second copy of the rows is never made. Defined beside LatePoseRoot. */
	bool UsesLatePoses();
}
