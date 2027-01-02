#pragma once

// What a session that did not end well left behind, offered at the next start as a capture.
//
// Each session writes a note at its start (CommunityShaders.session, beside the log) and deletes it at its end, so nothing runs inside a
// crash handler. A start that finds one keeps that session's logs and looks for what its faults wrote: crash dumps and reports, hang
// reports, the GPU's fault files. A capture's folder without its zip was cut off.

#include <cstdint>
#include <optional>
#include <string>

namespace Diagnostics::Sections::Recovery
{
	/** @brief By what the session left. The first that fits. */
	enum class End : std::uint8_t
	{
		DeviceLost,  // its own note, or the GPU's fault files
		Hang,        // a hang report
		Crash,       // a crash dump or a crash logger's report
		CutOff,      // it ended well, and a capture was still being written
		Unknown      // no fault wrote anything: the game was ended from outside, or a crash left no trace
	};

	/** @brief Before this session's log is opened, which overwrites the last one's. */
	void AtLoad();

	void LogFound();

	/** @brief The player closes the game: an end without a fault is a good one now. */
	void Closing();

	/** @brief The process is about to end. Most drivers leave no file that says so. Any thread. */
	void NoteDeviceLost();

	/** @brief The process is ended on purpose, without the exit handlers. */
	void EndedWell();

	/** @brief What the menu offers, until its zip is whole or it is discarded. Render thread. */
	std::optional<End> Offered();

	/** @brief Packages it as a capture, and discards it once the zip is whole. False when a capture runs. Render thread. */
	bool Package();

	/** @brief Forgets it and deletes the kept logs and the cut-off captures. The fault files stay. Render thread. */
	void Discard();
}
