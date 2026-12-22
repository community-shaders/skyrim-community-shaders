#pragma once

// What a session that did not end well left behind, offered at the next start as a capture.
//
// Nothing runs inside a crash handler for it. Each session writes a note at its start (CommunityShaders.session, beside the log) and deletes
// it at its end. A start that finds one keeps that session's logs, which it would overwrite, and looks for the files the session's faults
// wrote: the crash dump, a crash logger's report, hang reports, the GPU's fault files and the memory ledger's. A capture's folder without
// its zip was cut off while it was packaged, or before.

#include <cstdint>
#include <optional>
#include <string>

namespace Diagnostics::Sections::Recovery
{
	/** @brief How the session ended, by what it left. The first that fits. */
	enum class End : std::uint8_t
	{
		DeviceLost,  // the GPU's fault files
		Hang,        // a hang report
		Crash,       // a crash dump or a crash logger's report
		CutOff,      // it ended well, and a capture was still being written
		Unknown      // no fault wrote anything: the game was ended from outside, or a crash left no trace
	};

	/** @brief Before this session's log is opened, which overwrites the last one's. */
	void AtLoad();

	/** @brief Logs what AtLoad found. */
	void LogFound();

	/** @brief The player closes the game: from now on an end without a fault is a good one. */
	void Closing();

	/** @brief The process is ended on purpose, without the exit handlers. */
	void EndedWell();

	/** @brief What the menu offers, until it is packaged or discarded. Render thread. */
	std::optional<End> Offered();

	/** @brief Packages it as a capture. False when a capture runs. Render thread. */
	bool Package();

	/** @brief Forgets it and deletes the cut-off captures. The fault files stay. Render thread. */
	void Discard();
}
