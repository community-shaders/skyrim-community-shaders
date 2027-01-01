#pragma once

#include "EngineFix.h"

/**
 * @brief Keeps a purged exterior cell's memory until the background loader's task in flight has finished.
 *
 * The grid purge's drop (TESWorldSpace, SE 20027 / AE 20461) unlinks a cell from its worldspace's cellMap under the map's lock and deletes
 * it. The ModelLoader's BackgroundProcessThread (SE 12902 / AE 13049) looks cells up there without that lock (Actor::Load3D's reference
 * search, AE 20554 -> 19069): it reads the cell's flags and exterior data, then takes the cell's spin lock and walks its reference table.
 * When the cell is freed and reused before the lock, the walker spins forever on someone else's data, and the main thread waits for it.
 *
 * The cell's destructor still runs at the vanilla time and on the vanilla thread. It empties the reference table under the cell's lock,
 * so a later walker finds nothing. Only two frees move: the cell's block (its lock and table header) and its 0x28-byte exterior data
 * (read before the lock). They wait until no loader task that began before the drop is running. The loader publishes the epoch each
 * task began in and the dropping thread compares them at each drop, so nothing waits and no lock is shared with the loader. With the
 * loader idle, the cell is freed at once.
 */
struct CellFreeDeferFix : EngineFix
{
	std::string GetName() override { return "Cell Free Defer Fix"; }

	Result Install() override;
};
