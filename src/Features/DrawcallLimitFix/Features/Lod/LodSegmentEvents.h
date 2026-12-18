#pragma once

// The engine's LOD writers. Object LOD's segment events: hooks on the segment writers name each changed shape, and a coordinator
// component samples its drawn ranges again. Core owns the ranges. Terrain LOD's noise texture: its material is captured again.
// See dclf-architecture.md, "Object LOD: segments".

#include "SceneRenderer/Api/Feature.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

#include <cstddef>
#include <cstdint>
#include <string>

namespace DCLF::Features::Lod
{
	/** @brief Scene lane. Counters since the last report. */
	struct SegmentState
	{
		struct Stats
		{
			std::uint64_t events = 0, changed = 0;
		} stats;
	};

	/** @brief Follows every segment writer and the terrain chunk's noise texture write. */
	void InstallWriteHooks();
	/** @brief Scene lane, the queue's only consumer. */
	std::size_t DrainSegmentEvents(Api::KeySink& a_sink);

	/** @brief Registers the channel, its component and its report line. */
	void RegisterSegmentChannel(Api::InstallContext& a_context);
}
