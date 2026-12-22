#pragma once

// The diagnostic capture. A player asks for one while a problem is visible. It records a short window and writes one zip to send back.
//
// This folder is the core. It owns the phases, the sections' order, their deadlines and size limits, the manifest, the redaction and the
// zip. It knows no game, no renderer and no feature: what goes into the zip comes from the sections other code registers (Section.h),
// and what the core needs of its host comes through Host.h.
//
// A capture runs its sections in stages:
// - AsPlayed: before anything disturbs the frame.
// - Contents: sections that disturb it (extra passes, other recordings). One at a time, each done before the next begins.
// - Window: from the window's start to its end.
// - Finish: at the window's end.
// Then a worker writes every section's files and zips the folder.
//
// The render thread drives it from Present and never waits: a section says each Present whether it is done.

#include "Host.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace Diagnostics::Capture
{
	class Writer;

	enum class Phase : std::uint8_t
	{
		Idle,       // nothing running
		Armed,      // waiting for the menu to close
		Priming,    // the AsPlayed and Contents sections
		Recording,  // the window
		Finishing,  // the window ended, and sections still have results on their way
		Packaging,  // the worker writes the files and zips them
	};

	/** @brief What the menu shows. */
	struct Status
	{
		Phase phase = Phase::Idle;
		float progress = 0.0f;             // the window's elapsed fraction while recording
		std::filesystem::path lastResult;  // the last zip, or the folder when zipping failed
		std::string lastError;             // why the last capture failed, or why it is still a folder
	};

	/**
	 * @brief Starts a capture of a_seconds. From the menu it starts two seconds after the menu closes, so the menu is in neither the
	 * screenshot nor the timings. a_immediate starts it at the next Present, and starts one that still waits for the menu.
	 * Otherwise does nothing while a capture runs. Render thread.
	 */
	void Request(float a_seconds, bool a_immediate);

	/** @brief Stops the capture in any phase, turns off what its sections turned on and deletes its files. Render thread. */
	void Cancel();

	/**
	 * @brief Packages files there already are as a capture without a window: a_write fills the folder on the packaging worker. a_name is
	 * the manifest's key when it fails. False when a capture runs. Render thread.
	 */
	bool PackageFiles(std::string a_name, std::function<void(Writer&)> a_write);

	/** @brief The name a capture's zip has until it is whole. Any thread. */
	std::filesystem::path UnfinishedZip(const std::filesystem::path& a_folder);

	/** @brief The capture's state, for the menu. Render thread. */
	Status GetStatus();

	/** @brief The phase alone. Any thread. */
	Phase CurrentPhase();

	/** @brief Advances the capture. One relaxed load while none runs. Render thread, every Present. */
	void OnPresent();

	/** @brief The registered sections that still have something turned on. Empty after a capture ended, however it ended. Render thread. */
	std::vector<std::string> StillArmed();
}
