#pragma once

/**
 * @brief Fixes the large reference bugs: LOD that stays visible on top of the full models of a cell.
 *
 * The game counts the large references of a cell that still have to load, and hides their LOD when none is left. It
 * counts some it never counts down again: deleted, disabled or too small ones, and the slots that overridden ones leave.
 *
 * It also stops hiding any LOD once the world map has asked for object LOD of a level the load order has no files for.
 */
namespace LargeReferenceFix
{
	/**
	 * @brief Patches the game's handling of large references.
	 * @return Whether it's patched; false if the code isn't as expected, which is then left as it is.
	 */
	bool Install();
}
