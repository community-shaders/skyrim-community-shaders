#pragma once

#include "EngineFix.h"

/**
 * @brief Keeps a purged exterior cell's memory until the background loader's task in flight has finished.
 *
 * The grid purge's drop (TESWorldSpace, SE 20027 / AE 20461, from TESDataHandler::UnloadCell) unlinks a cell from its
 * worldspace's cellMap under the map's lock and deletes it. The ModelLoader's BackgroundProcessThread (SE 12902 / AE 13049)
 * looks cells up in cellMap without that lock (Actor::Load3D's reference search, AE 20554 -> 19069): it reads the cell's
 * flags and exterior data, then takes the cell's spin lock and walks its reference table. A cell freed and reused between
 * the lookup and the lock leaves the walker spinning on a lock word that is now someone else's data, and the main thread
 * waiting on the walker's task forever.
 *
 * The fix runs the cell's destructor at the vanilla time and on the vanilla thread, so every engine side effect keeps its
 * order: the destructor already releases the references and empties the table under the cell's lock, which leaves a
 * walker that reaches the lock afterwards with an empty table. Only two frees move: the cell's block (its lock word and
 * table header) and its 0x28-byte exterior data block (the walk reads its grid position before taking the lock). They
 * wait until no loader task that began before the drop is still running. The loader publishes the epoch each task began
 * in (two atomic stores around the task's run); the dropping thread compares them at each drop, so nothing waits and no lock
 * is shared with the loader. With the loader idle at the drop, the cell is freed at once, as in vanilla.
 *
 * Plan and evidence: docs/development/plans/cell-free-defer.md.
 */
struct CellFreeDeferFix : EngineFix
{
	std::string GetName() override { return "Cell Free Defer Fix"; }

	void Install() override;
};
