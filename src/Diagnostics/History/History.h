#pragma once

// What changed about the frame while no capture ran: the last graph builds and attaches, runs that were skipped, size and mode changes and
// long frames, always kept in rings of a fixed size. A capture takes them as history/, so it reaches back to before its button was pressed.

#include <cstdint>
#include <string_view>

namespace Diagnostics::History
{
	/** @brief Each has a ring of its own, so that a frequent one does not push a rare one out. */
	enum class Kind : std::uint8_t
	{
		Build,      // a graph build asked for, attached, refused or failed
		Skipped,    // an epoch or a scene pass that did not run
		Size,       // a size, the upscaler, its quality or frame generation
		LongFrame,  // a present that came late
		Count
	};

	/** @brief Any thread, no lock. What does not fit in the ring's row is cut off. */
	void Note(Kind a_kind, std::string_view a_what, std::string_view a_detail);

	/** @brief The presenting thread, every Present. */
	void OnPresent();

	/** @brief Install only. */
	void Register();
}
