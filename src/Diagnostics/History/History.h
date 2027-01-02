#pragma once

// The last graph builds, skipped runs, size changes, long frames and menus, always kept in rings, so that a capture (history/) reaches back to
// before its button was pressed.

#include <cstdint>
#include <string_view>

namespace Diagnostics::History
{
	/** @brief Each has its own ring, so that a frequent one does not push a rare one out. */
	enum class Kind : std::uint8_t
	{
		Build,      // a graph build asked for, attached, refused or failed
		Skipped,    // an epoch or a scene pass that did not run
		Size,       // a size, the upscaler, its quality or frame generation
		LongFrame,  // a present that came late
		Menu,       // a menu that opened or closed
		Count
	};

	/** @brief Any thread, no lock. Long texts are cut off. */
	void Note(Kind a_kind, std::string_view a_what, std::string_view a_detail);

	/** @brief The presenting thread, every Present. */
	void OnPresent();

	/** @brief Install only. */
	void Register();
}
