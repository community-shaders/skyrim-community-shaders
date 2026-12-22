#pragma once

// DCLF's part of the diagnostic capture (Diagnostics/Capture/Capture.h): the scene renderer's state, reports and census, the poses, meshes,
// screen buffers, water, portals, culling and shadows, and its columns of frames.csv. docs/development/diagnostic-capture.md lists the files.

namespace DCLF::CaptureSections
{
	/** @brief SKSE's PostPostLoad, before the features': registers the sections. Whether DCLF runs is asked at each capture. */
	void Install();
}
