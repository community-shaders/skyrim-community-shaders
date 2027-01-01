#pragma once

#include "SceneRenderer/Scene/Coordinator/State/DependentIndex.h"

// The entries under each property, root and category node, and the root owners.

namespace SceneRenderer::Scene
{
	struct CoordinatorDependents
	{
		std::vector<const RE::NiAVObject*> dirtyRoots;
		DependentIndex propertyDependents;  // Tracked::propertyListings
		DependentIndex categoryMembers;     // for a cell that goes away and for a category's hidden event
		DependentIndex rootDependents;      // by Tracked::listedRoot

		/** @brief References handed out are copies of these, never made from a key, which may name a dead node. */
		ankerl::unordered_dense::map<const RE::NiAVObject*, RE::NiPointer<RE::NiAVObject>> rootOwners;
		/** @brief Their property's record has effect data (EffectDataShapes.h). Changed since the last list was published. */
		ankerl::unordered_dense::map<const RE::BSGeometry*, RE::NiPointer<RE::BSGeometry>> effectDataShapes;  // holder: DCLF.Coordinator.EffectDataShapes
		bool effectDataShapesChanged = false;
		bool unownedRootLogged = false;  // a root handed out unlisted, a defect
		// Without its last dependent the root is a key that may be gone.
		ankerl::unordered_dense::map<const RE::NiAVObject*, const void*> rootReference;
		ankerl::unordered_dense::map<const void*, const RE::NiAVObject*> referenceRoot;
	};
}
