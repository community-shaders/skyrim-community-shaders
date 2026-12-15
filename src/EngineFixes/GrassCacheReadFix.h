#pragma once

#include "EngineFix.h"

/**
 * @brief Gives the grass cache loader a read buffer as large as the group it reads.
 *
 * The constructor of a grass instance group read from a grass cache file (SE 74607 / AE 76339, called by the direct and the queued
 * file add) takes 0x40000 bytes of the thread's scrap heap and reads all of the group's records into them without a bound: 8192
 * blades at 32 bytes each. The engine never caches more, since it collects a cell's blades in a buffer of the same size and drops
 * the rest (BSMultiStreamInstanceTriShape::AddInstances), but a cache made by another tool can hold larger groups. Reading one
 * writes the rest of its records over whatever follows the buffer. Engine Fixes serves the scrap heap from the game's general
 * heap, so that is any other object, and the game crashes later somewhere unrelated: in the allocator's free lists, Havok, or an
 * animation graph.
 */
struct GrassCacheReadFix : EngineFix
{
	std::string GetName() override { return "Grass Cache Read Fix"; }

	void Install() override;
};
