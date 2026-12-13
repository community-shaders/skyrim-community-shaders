#pragma once

#include "EngineFix.h"

/**
 * @brief Clears the water phantoms' pointers to a cell's current array before the array is freed.
 *
 * ExtraWaterData's deleting destructor (vtable slot 0) frees its current array (BSCurrent::ActionArray). A water phantom's node in
 * BGSWaterCollisionManager's list keeps a pointer to the array it was given (+0x38; a bshkAutoWater's is a cell's array), and nothing
 * clears it: a cell leaves the exterior buffer and is destroyed (TES's buffer purge from Main::Update, AE 13369 to the cell's
 * destructor, AE 18877) while the phantom of a water reference in it is still in the world, listed and active, so the next water
 * collision update reads the freed array. That lasts a few frames, and up to seconds where the reference's 3D is released later
 * (native). The update skips a node without an array (no current zones).
 */
struct WaterCurrentLifetimeFix : EngineFix
{
	std::string GetName() override { return "Water Current Lifetime Fix"; }
	void Install() override;
};
