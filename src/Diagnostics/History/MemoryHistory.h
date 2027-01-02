#pragma once

// The process's memory over the session, for history/memory.csv: a row every few seconds and one at each load. When the rows are full,
// every second plain one goes and the time between them doubles. Each load and every tenth minute also write a log line.

#include <cstdint>
#include <string>
#include <string_view>

namespace Diagnostics::History::Memory
{
	/** @brief The game thread, for the loading and the main menu. The next row is named by it. */
	void NoteMenu(std::string_view a_menu, bool a_opening);

	/** @brief The hang watchdog's thread, once a second. Also warns when Windows runs out of memory. */
	void Tick();

	/** @brief Any thread: what the game holds and the machine has left, as text for the log. */
	std::string Now();

	/** @brief Any thread. a_now: the time on Util::ClockNs that the rows count from. */
	std::string Csv(std::int64_t a_now);
}
