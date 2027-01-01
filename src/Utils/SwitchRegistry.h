#pragma once

// Every switch the game knows: one table (SwitchTable.h). Reads through Switches are checked against it, so a switch no one listed shows up
// in the log.

#include <cstdint>
#include <string_view>

namespace SwitchRegistry
{
	/** @brief What a switch is for. DCLF's startup summary groups its switches by this. */
	enum class Kind : std::uint8_t
	{
		Feature,     ///< changes how the game runs or draws
		Parity,      ///< checks CS's data against the engine's
		Diagnostic,  ///< a log, a measurement, or a changed setting that narrows a fault down
		Test,        ///< for the lab: Release builds ignore it
		Other,       ///< none given; a row of the table needs one of the others
	};

	struct Row
	{
		std::string_view name;
		Kind kind = Kind::Other;
		std::string_view reduced;  ///< the values that leave out a part of DCLF, separated by '|', for its startup log
		std::string_view description;
	};

	/** @brief The table's row for a_name, or null. */
	const Row* Find(std::string_view a_name);

	/** @brief Whether a_name is a switch. The libraries' switches (ORG_, BASICRHI_, DXVK_, ...) are known by their prefix. */
	bool Known(std::string_view a_name);

	/** @brief Any thread: a switch was read. A name the registry does not know is logged once. */
	void NoteRead(std::string_view a_name);
}
