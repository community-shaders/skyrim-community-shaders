#pragma once

// The capture's mesh/ folder: what drew each pixel of the anchor frame (Diagnostics/Sections/Anchor.h), and whether the bytes it was drawn
// from are still the engine's.
// - The object picture (ObjectPicture.h) and a screenshot of the same frame.
// - Every mesh drawn in it, its vertices, its indices and its index pool range read back from the GPU and compared with the checksum
//   of what the engine gave.
// - The meshes' histories: made, moved, given a range, drawn ranges changed.
// - The bytes of each mesh that fails, and of the drawn object LOD.
// The render thread submits the copies and asks for them each Present. Workers read and check them.
// mesh/README.txt describes the files. tools/read-mesh-capture.py reads them for a pixel.

#include "Diagnostics/Sections/Anchor.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <string>
#include <utility>
#include <vector>

namespace DCLF::Diagnostics::MeshCapture
{
	/** @brief Adds what the check needs of the anchor frame. a_runs: whether the scene renderer draws this session. */
	void Install(bool (*a_runs)());

	/** @brief Whether one runs: from the anchor's Begin until TakeNotes or Cancel. Render thread. */
	bool Active();

	/** @brief Render thread, once the anchor frame is there. False, with the reason, when there is nothing to check. */
	bool Begin(const ::Diagnostics::Anchor::Result* a_anchor, std::string& a_why);

	/** @brief Render thread, every Present after Begin, until it returns true: the folder is written. */
	bool OnPresent();

	/** @brief Render thread, once OnPresent returned true: the manifest's sections and their states. */
	std::vector<std::pair<std::string, std::string>> TakeNotes();

	/** @brief Render thread. Gives back what the anchor's Begin took. Does nothing without one. */
	void Cancel();
}
