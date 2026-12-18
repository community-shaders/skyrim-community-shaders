#pragma once

#include "EngineFix.h"

/**
 * @brief Puts a reader-writer lock around BGSSaveLoadGame's references maps.
 *
 * BGSSaveLoadGame keeps three hash maps for references the save system tracks (BGSSaveLoadReferencesMap at +0xC8): moved
 * references, and the created and moved references filed by interior cell and by worldspace grid cell. The engine reads and
 * changes them from several threads without a lock:
 * - the cell loader on IO threads looks up every REFR record it reads in the moved references (SE 34651 / AE 35573), and
 *   takes a cell's list out of the cell maps when it initialises the cell (SE 35003 / AE 35909);
 * - the main thread and job threads add to them when a changed reference unloads, moves to another cell or changes process
 *   level (SE 34648 / AE 35570), and remove from them when one is restored (SE 34647 / AE 35569);
 * - new game, load and save clear or rebuild them.
 * A lookup that runs while another thread inserts, erases or grows the moved references can follow a chain link that is
 * being rewritten. The link reads null and the IO thread crashes on address 0 (AE 35573+0x45, `cmp [rax], edi`).
 *
 * Lookups take the lock shared. The map operations take it exclusive. The lock is only held inside those leaf operations,
 * which allocate and free memory but never wait on IO or on another thread, so it can't deadlock against the engine's IO pause
 * (the save path pauses IO before it touches the maps) or the cell locks the unload path holds around them. The cell take
 * also creates and restores references after it has taken the cell's list out of the map. The lock is let go before that
 * part, at its first call out (the changes map lookup), so those calls run unlocked and take the lock again in the
 * operations they reach. A thread that already holds it exclusive goes straight through, because SE's clear calls another
 * hooked clear.
 */
struct ReferencesMapLockFix : EngineFix
{
	std::string GetName() override { return "References Map Lock Fix"; }

	void Install() override;
};
