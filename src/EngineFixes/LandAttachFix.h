#pragma once

#include "EngineFix.h"

/**
 * @brief Attaches a grid cell's land quadrants under the terrain manager's lock, and builds each quadrant's mesh once per attach.
 *
 * TESObjectLAND::AttachQuadMeshes stores each quadrant node in the land's loaded data before it gives the node its geometry. The main
 * thread does this for cells already in TES's grid. The terrain manager update runs beside it on a job thread ("Partial Terrain Manager
 * Update") and, after a LOD swap, walks the grid's lands in TES::InitDistantTextureBlending, which reads each quadrant node's first child
 * without a null check. The update holds its recursive lock for the whole walk, so the attach takes the same lock. Lands of cells
 * outside the grid (the cell loader's preloads on IO threads) are not walked, and attach without it.
 *
 * The attach asks for one quadrant shape at a time, and each request rebuilds all four, so the engine builds 16 shapes and keeps 4. A
 * repeat request inside the same attach gets the shape already built.
 */
struct LandAttachFix : EngineFix
{
	std::string GetName() override { return "Land Attach Fix"; }

	Result Install() override;
};
