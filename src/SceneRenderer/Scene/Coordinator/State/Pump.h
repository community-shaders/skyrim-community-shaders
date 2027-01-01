#pragma once

#include "SceneRenderer/Scene/Model/Publication.h"
#include "SceneRenderer/Scene/SceneWake.h"
#include "Snapshot/Holders.h"

#include <optional>

// The pass mode, the publication key and its pacing, and what a pass holds for the frame.

namespace SceneRenderer::Scene
{
	struct CoordinatorPump
	{
		std::atomic<bool> passesFull{ false };
		using PublishKey = SceneRenderer::PublishKey;
		std::optional<PublishKey> publishedKey;  // empty before the first
		std::uint64_t publishedWorld = 0;        // the last publication's world stamp
		bool publishForced = false;              // a coordinator input wants one
		// Of the last publication, and the layout it was copied at.
		std::shared_ptr<const SceneCoverage::Tracked> publishedTracked;
		std::uint64_t publishedTrackedLayout = 0;
		// Between two worlds no pass publishes. Unless it is the frame's own pass or the first, a pass publishes only once the snapshot builder
		// took the last publication. Otherwise its changes ride the next one.
		std::uint32_t passSources = 0;  // SceneWake bits of the running pass
		bool passTookFrameInputs = false;
		/** @brief Since the last report. */
		struct PumpStats
		{
			std::uint64_t passes = 0, unchanged = 0, published = 0;
			double ms = 0.0, maxMs = 0.0;
			std::uint32_t firstFrame = 0;
		} pumpStats;
	};
}
