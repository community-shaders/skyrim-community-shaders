#pragma once

// The diagnostic capture's screen/ folder. It answers one question: which screen buffer has the wrong size, and which pass made it.
// A pass or a constant that kept an earlier render size lights only part of the screen, and the log does not show it.
// - The sizes every pass of the played frame was given, from the capture's record of it (frame/), against the frame's and every earlier
//   size of the session.
// - Every screen-sized texture: shape, format, last writer, how much that pass wrote.
// - Pictures of them, from the capture's copies of what the anchor frame's passes wrote (Diagnostics/Sections/Anchor.h).
// - A check of each picture for a straight edge at an earlier render size.
// The section takes nothing itself. A worker makes the folder from what the capture has.

#include "Diagnostics/Sections/Anchor.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "RenderGraph/Frame/SizeHistory.h"

#include <string>
#include <utility>
#include <vector>

namespace DCLF::Screen
{
	/** @brief One file of the folder: its path under screen/, and its bytes. */
	using File = std::pair<std::string, std::string>;

	/** @brief The folder's files, the findings in summary.txt. Packaging worker. Throws when the frame's record cannot be read. */
	std::vector<File> Files(const ::Diagnostics::Anchor::Result& a_anchor, ::RenderGraph::Frame::SizeHistory::History a_history);
}
