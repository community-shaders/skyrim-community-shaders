#pragma once

#include "EngineFix.h"

/**
 * @brief Puts a lock around the timers of the idles a reference played recently.
 *
 * Each loaded reference keeps the replay delays of its idles that still run in a small array of pointers, the first member of its
 * LOADED_REF_DATA. The engine uses it from several jobs without a lock:
 * - each actor's animation update counts the timers down and removes the ones that ran out (SE 19728 / AE 20122);
 * - an action that plays an idle adds one (SE 38049, called by 38048; inlined in AE 39004), also from the "Animation files" job, which
 *   runs beside the "Actor animation" job;
 * - the idle picker looks an idle up in it (SE 24067 / AE 24570).
 * An add can move the array to a larger buffer. A countdown that still walks the old one computes a removal index far out of range
 * and moves hundreds of kilobytes of the game's heap by one pointer, and every thread that uses that memory crashes.
 *
 * The countdown and the add take the lock exclusive. The picker gets a copy made under it, because it evaluates conditions, which can
 * run any engine code. The lock is only held inside code that allocates and frees memory and calls nothing else.
 */
struct IdleTimersLockFix : EngineFix
{
	std::string GetName() override { return "Idle Timers Lock Fix"; }

	Result Install() override;
};
