#pragma once

// The diagnostic capture. A player asks for one while a problem is visible. It records a short window and writes one zip to send back.
//
// This folder is the core. It knows no game, no renderer and no feature: what goes into the zip comes from the sections other code
// registers (Section.h), and what the core needs of its host comes through Host.h.
//
// A capture runs its sections in stages:
// - AsPlayed: before anything disturbs the frame.
// - Contents: sections that disturb it, one at a time.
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
		Finishing,  // sections still have results on their way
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
	 * @brief Starts a capture of a_seconds, two seconds after the menu closes, so that the menu is in neither the screenshot nor the
	 * timings. a_immediate starts it at the next Present, also one that still waits for the menu. Otherwise does nothing while a capture
	 * runs. Render thread.
	 */
	void Request(float a_seconds, bool a_immediate);

	/** @brief Stops the capture in any phase and deletes its files. Render thread. */
	void Cancel();

	/**
	 * @brief Packages existing files as a capture without a window: a_write fills the folder on the packaging worker. a_name is the
	 * manifest's key when it fails. a_whenWhole runs once the zip is whole, with every file, and can no longer be cancelled: only then may the files it was
	 * made from be deleted. False when a capture runs. Render thread, a_whenWhole too.
	 */
	bool PackageFiles(std::string a_name, std::function<void(Writer&)> a_write, std::function<void()> a_whenWhole = {});

	/** @brief The name a capture's zip has until it is whole. Any thread. */
	std::filesystem::path UnfinishedZip(const std::filesystem::path& a_folder);

	/** @brief Render thread. */
	Status GetStatus();

	/** @brief Any thread. */
	Phase CurrentPhase();

	/** @brief Advances the capture. Render thread, every Present. */
	void OnPresent();

	/** @brief The sections that still have something turned on: none after a capture ended, however it ended. Render thread. */
	std::vector<std::string> StillArmed();
}
