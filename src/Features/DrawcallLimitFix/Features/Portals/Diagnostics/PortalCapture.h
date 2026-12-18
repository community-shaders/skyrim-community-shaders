#pragma once

// The diagnostic capture's portals.txt. The capture asks for one portal dump when its window starts. The next Build with a
// portal graph with rooms takes it, whatever CS_DCLF_PORTAL_DUMP is set to, and the first full judge after that Build adds the
// roots: a line per root, as CS_DCLF_PORTAL_DUMP=2 logs, and the sample with chains and the engine's cull path. The lines stay
// here until the capture takes them. None go to the log, unless the switch's own dump falls on the same Build.
// The room placement ring (Diagnostics/RoomPlacementTrace.cpp) keeps the last placements in interiors with rooms, copied in
// SceneWriterFramework's cell placement hook, so the capture can list the current cell's.
// Any thread: a mutex guards each part.

#include <cstdint>
#include <string>
#include <vector>
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

namespace DCLF::Features::Portals::CaptureDump
{
	/** @brief Asks for a dump for capture a_capture. Replaces an earlier request and its lines. The capture's render thread. */
	void Request(std::uint32_t a_capture);

	/** @brief The capture's window ended: a dump no Build has taken yet is not taken. */
	void EndWindow();

	/** @brief True when the dump has nothing more to add: none asked, none taken in the window, or its roots are in. */
	bool Settled();

	/** @brief What Take returns: portals.txt's walk and roots, or why there is no walk. */
	struct Taken
	{
		std::string text;    // empty when no walk was dumped
		std::string absent;  // why not, when text is empty
	};

	/** @brief Takes capture a_capture's lines and ends its request. */
	Taken Take(std::uint32_t a_capture);

	/** @brief Drops the request and its lines. */
	void Cancel();

	/**
	 * @brief The ring's room placements in the cell a_cell (a form ID), oldest first, as portals.txt's placements section.
	 * Says so in one line when the ring is off or holds none of the cell's. Defined in Diagnostics/RoomPlacementTrace.cpp.
	 */
	std::string PlacementText(std::uint32_t a_cell);

	/** @brief Whether the ring holds a placement in the cell a_cell. Defined in Diagnostics/RoomPlacementTrace.cpp. */
	bool HasPlacements(std::uint32_t a_cell);

	/** @brief PortalViews: whether this Build's walk is the capture's dump, and for which capture. In Build. */
	bool ClaimWalk(std::uint32_t& a_capture);

	/** @brief PortalViews: the walk's lines, at the dump's end. a_frame is the walk's scene frame. */
	void PutWalk(std::uint32_t a_capture, std::uint32_t a_frame, std::vector<std::string> a_lines);

	/** @brief PortalViews: the roots' lines from the first full judge after the walk. The judge's thread. */
	void PutRoots(std::uint32_t a_capture, std::vector<std::string> a_lines);
}
