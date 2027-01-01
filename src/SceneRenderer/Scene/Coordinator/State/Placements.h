#pragma once

// The walk's placement plans and the planned set they diff against, the movers, moving and still roots, and move events.

namespace SceneRenderer::Scene
{
	struct CoordinatorPlacements
	{
		std::shared_ptr<PlacementPlan> placementPlan;  // the walk's open one
		// The finished ones no publication took yet, in order. The next publication carries them all.
		std::vector<std::shared_ptr<PlacementPlan>> placementPlansReady;
		/** @brief Keys only, since a reference dropped by a pass would be released on the lane. Making a plan copies the owners' references. */
		ankerl::unordered_dense::set<RE::BSGeometry*> moverSet;
		ankerl::unordered_dense::set<const RE::NiAVObject*> stillRoots;
		bool placementDirty = true;
		std::uint64_t plannedWorld = 0;  // the last plan's world stamp
		using PlannedKey = PlacementPlan::Key;
		/** @brief As the plans so far left it, matching FrameValues' kept set. */
		ankerl::unordered_dense::map<const void*, PlannedKey> plannedMovers;
		ankerl::unordered_dense::map<const RE::NiAVObject*, ankerl::unordered_dense::map<const void*, PlannedKey>> plannedRoots;  // node to dependents
		std::uint32_t plannedObjectSlots = 0, plannedBoneCapacity = 0;
		LogCursor placementCursor;
		// Keys that may differ from the planned set. A duplicate compares equal the second time.
		std::vector<RE::BSGeometry*> placementMoversTouched;
		std::vector<const RE::NiAVObject*> placementRootsTouched;
		std::vector<std::pair<const RE::NiAVObject*, const void*>> placementDependentsTouched;
		ankerl::unordered_dense::set<const void*> mirrorMotionNodes, mirrorSkinGeometries;
		/** @brief Listed in the plan instead of an entry when the root's bound is the entry's only motion. */
		struct MovingRoot
		{
			const void* key = nullptr;  // its reference
			const RE::NiNode* categoryNode = nullptr;
		};
		ankerl::unordered_dense::map<const RE::NiAVObject*, MovingRoot> movingRoots;
		std::array<const RE::NiNode*, Extensions::kViewSets> plannedViewRoots{};  // viewRoots as the planned keys took them. A change makes the set anew
		// Their roots are listed whatever RootMoves says, since cell updates recompute a still root's bound.
		std::vector<const void*> movedKeys;
		ankerl::unordered_dense::map<const RE::NiAVObject*, bool> rootMotion;
	};
}
