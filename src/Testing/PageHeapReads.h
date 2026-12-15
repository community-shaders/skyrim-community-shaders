#pragma once

/**
 * @brief Lets a run under Windows page heap continue past bad reads that are not ours.
 *
 * The game and other mods read freed or past-the-end heap memory in places where a normal heap hides it; page heap stops the game at
 * each. With CS_PAGE_HEAP_READS=log, such a read is logged once per instruction, with its callers, and its page is opened
 * for reading so the code goes on. Any bad write still stops the game, and so does a bad read by this DLL, directly or through the
 * C runtime or Windows (a memcpy it called).
 *
 * What this hides: later bad reads of a page once it is open, and what such a read does with the value it got. The page stays
 * closed for writes until the heap uses it again.
 */
namespace Testing
{
	/** @brief Installs the handler when the switch asks for it. Call after CrashDump::Start, so it runs before that handler logs. */
	void InstallPageHeapReads();
}
