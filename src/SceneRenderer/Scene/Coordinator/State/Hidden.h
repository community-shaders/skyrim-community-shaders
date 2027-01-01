#pragma once

#include "SceneRenderer/Scene/Coordinator/State/DependentIndex.h"

// The entries by the nodes on their chain, and the hidden stores announced again at a later capture.

namespace SceneRenderer::Scene
{
	struct CoordinatorHidden
	{
		DependentIndex hiddenDependents;  // Tracked::hiddenChain
		struct BatchHidden
		{
			const void* key = nullptr;
			bool hidden = false;
			std::uint64_t sequence = 0;  // after the store
		};
		std::vector<BatchHidden> batchHidden;
		/** @brief Hidden events newer than the capture the pass judged by, announced again at the first later one. Keys only. */
		ankerl::unordered_dense::map<const void*, std::uint64_t> hiddenAhead;
		/** @brief The same for the map's nodes, ahead of the frame's map value (MapHide). Keys only. */
		ankerl::unordered_dense::map<const void*, std::uint64_t> mapAhead;
		bool verdictMapHides = false;  // the map value the verdicts were taken with
		// The map's nodes the entries were marked by. Keys only.
		ankerl::unordered_dense::set<const void*> mapNodesJudged;
		std::uint64_t mapNodesGeneration = 0;
		// What the verdicts were taken with (FrameGlobals).
		std::uint64_t verdictViewRootBits = 0;
		const void* verdictThirdPersonRoot = nullptr;
	};
}
