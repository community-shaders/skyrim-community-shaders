#pragma once

#include "SceneRenderer/Render/Impl/SnapshotBuilder.h"

// Included by Impl.h after Impl/SnapshotBuilder.h.

namespace SceneRenderer
{
	// Since the last report.
	struct ImplStats
	{
		std::uint64_t shadowUnbuilt = 0;  // covered frames whose publication had no shadow payload
		ForwardStats forward;
		// Per main epoch, covered frames with no payload for the main resources.
		std::array<std::uint64_t, 2> unbuilt{};
	};
}
