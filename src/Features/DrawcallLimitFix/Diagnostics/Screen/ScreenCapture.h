#pragma once

// The diagnostic capture's screen/ folder. It answers one question: which screen buffer has the wrong size, and which pass made it.
// A pass or a constant that kept an earlier render size lights only part of the screen, and the log does not show it.
// - The sizes every pass was given (RenderGraph/PassSizes.h), against the frame's and every earlier size of the session.
// - Every screen-sized texture: shape, format, last writer, how much that pass wrote.
// - Reduced pictures of them, in two sets. before/ has what outlives the frame, taken with every other stage's recordings as the
//   player had them. used/ has every texture where it is used, with the stages built again, which may cure a value kept in a recording.
// - A check of each picture for a straight edge at an earlier render size.
// It runs ahead of the capture's timings, whose switch records every pass again. Nothing runs outside a capture but the size
// history (RenderGraph/Frame/SizeHistory.h) and the note a kept recording makes when it is recorded.

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

namespace DCLF::Screen
{
	struct Recording;

	/** @brief Starts the section. Why it cannot, or empty. Render thread. */
	std::string Begin();

	/** @brief Advances it. True once it has everything that is coming (a few seconds at most), or when none was begun. Render thread, every Present. */
	bool Poll();

	/** @brief Ends it and returns what it has, null when none was begun. Render thread. */
	std::shared_ptr<Recording> Take();

	/** @brief Whether one runs: from Begin until Take or Cancel. Render thread. */
	bool Active();

	/** @brief Drops it. Render thread. */
	void Cancel();

	/** @brief One file of the folder: its path under screen/, and its bytes. */
	using File = std::pair<std::string, std::string>;

	/** @brief The folder's files, the findings in summary.txt. Packaging worker. */
	std::vector<File> Files(Recording& a_recording);
}
