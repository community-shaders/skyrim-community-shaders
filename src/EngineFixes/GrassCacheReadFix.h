#pragma once

#include "EngineFix.h"

/**
 * @brief Gives the grass cache loader a read buffer as large as the group it reads.
 *
 * The constructor of a grass instance group read from a cache file (SE 74607 / AE 76339) takes 0x40000 bytes of the thread's scrap heap and
 * reads all of the group's records into them without a bound: 8192 blades at 32 bytes each. The engine never caches more
 * (BSMultiStreamInstanceTriShape::AddInstances drops the rest), but a cache made by another tool can hold larger groups. Their records
 * overwrite what follows the buffer. Engine Fixes serves the scrap heap from the game's general heap, so that is any other object, and
 * the game crashes later somewhere unrelated.
 */
struct GrassCacheReadFix : EngineFix
{
	std::string GetName() override { return "Grass Cache Read Fix"; }

	Result Install() override;
};
