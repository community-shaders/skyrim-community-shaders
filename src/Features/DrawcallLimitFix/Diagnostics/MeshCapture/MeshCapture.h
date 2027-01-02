#pragma once

// The capture's mesh/ folder: what drew each pixel of the anchor frame (Diagnostics/Sections/Anchor.h), and whether the bytes it was drawn
// from are still the engine's. The render thread submits the copies and asks for them each Present. Workers read and check them.
// mesh/README.txt (kReadme) describes the files. "tools/capture/capture.py pixel" and "mesh" read them.

namespace DCLF::Diagnostics::MeshCapture
{
	/** @brief Registers the section and what it needs of the anchor frame. a_runs: whether the scene renderer draws this session. */
	void Install(bool (*a_runs)());
}
