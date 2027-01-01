#pragma once

#include "EngineFix.h"

/**
 * @brief Gives grass generation a random generator of its own, so a cell grows the same plants on every load.
 *
 * BGSGrassManager::AddCellGrass (SE 15204 / AE 15372, on the IO thread) seeds the game's random generator with the cell's X times its Y, then
 * draws a number for every density test, position, height and rotation. Every thread draws from that one generator without a lock, and
 * each number another thread takes meanwhile shifts the rest of the cell's sequence.
 *
 * While a thread generates a cell, its seed and its draws go to a generator that only it uses. The seed and the algorithm stay the
 * engine's, so the grass is what the engine places when nothing disturbs it.
 */
struct GrassPlacementFix : EngineFix
{
	std::string GetName() override { return "Grass Placement Fix"; }

	Result Install() override;
};
