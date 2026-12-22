#pragma once

/**
 * @brief Chooses between the load order's LOD4 terrain and the generated one, block by block, as the game loads it.
 *
 * Extended Materials' terrain virtual texture draws LOD4 land from the LAND records, on the load order's own meshes. The
 * generated blocks are in a folder of their own (terrain.lod4Apart in the request), and used without the virtual texture,
 * or where the load order has no mesh for a block. The farther levels have the game's names and always load.
 */
namespace TerrainLOD4
{
	/** @brief Hooks the functions that name a terrain block's files. False when they aren't as expected; nothing changes then. */
	bool Install();
}
