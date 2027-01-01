#pragma once

#include "EngineFix.h"

/**
 * @brief Clears the water phantoms' pointers to a cell's current array before the array is freed.
 *
 * ExtraWaterData's deleting destructor (vtable slot 0) frees its current array (BSCurrent::ActionArray). A water phantom's node in
 * BGSWaterCollisionManager's list keeps a pointer to the array it was given (+0x38), and nothing clears it. A purged exterior cell (AE 13369
 * to the cell's destructor, AE 18877) can go while the phantom of a water reference in it is still listed, so the next water collision
 * update reads the freed array. The update skips a node without an array.
 */
struct WaterCurrentLifetimeFix : EngineFix
{
	std::string GetName() override { return "Water Current Lifetime Fix"; }
	Result Install() override;
};
