#pragma once

// The capture's mesh/ folder: what drew each pixel of one frame, and whether the bytes it was drawn from are still the engine's.
// - The object picture (ObjectPicture.h) and a screenshot of the same frame.
// - Every mesh drawn in it, its vertices, its indices and its index pool range read back from the GPU and compared with the checksum
//   of what the engine gave.
// - The meshes' histories: made, moved, given a range, drawn ranges changed.
// - The bytes of each mesh that fails, and of the drawn object LOD.
// mesh/README.txt describes the files. tools/read-mesh-capture.py reads them for a pixel.

#include <filesystem>
#include <string>
#include <utility>
#include <vector>
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

namespace DCLF::Diagnostics::MeshCapture
{
	/** @brief Render thread, when a capture starts. a_dir exists. a_keep is let go once nothing writes into it. */
	void Begin(std::filesystem::path a_dir, std::shared_ptr<const void> a_keep);

	/** @brief Whether one runs: from Begin until TakeNotes or Cancel. Render thread. */
	bool Active();

	/**
	 * @brief Render thread, every Present after Begin, until it returns true: the folder is written. It waits for the GPU and reads
	 * the meshes back in one go, so one of the calls takes long.
	 */
	bool OnPresent();

	/** @brief Render thread, once OnPresent returned true: the manifest's sections and their states. */
	std::vector<std::pair<std::string, std::string>> TakeNotes();

	/** @brief Render thread. Gives back what Begin took. Does nothing without one. */
	void Cancel();
}
