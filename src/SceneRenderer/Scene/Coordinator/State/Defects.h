#pragma once

#include <cstdint>
#include <string>

// The marked counts of the coordinator's report. Each should stay 0.

namespace SceneRenderer::Scene
{
	struct CoordinatorDefects
	{
		struct Defects
		{
			std::uint64_t materialsUncovered = 0;       // material records the port could not make
			std::uint64_t propertiesUnpinned = 0;       // held without a pin
			std::uint64_t fadeNodesUnpinned = 0;        // on the geometry's mirror chain, so its attach should have pinned them
			std::uint64_t subtreesUnmirrored = 0;       // a category walk's subtrees with a record missing (Miss::Unmirrored)
			std::uint64_t geometriesUnmirrored = 0;     // tracked geometries without a mirror record
			std::uint64_t categoryChildrenMissing = 0;  // new category nodes without a mirror record
			std::uint64_t patchedMembers = 0;           // members a pass's patch rebound in place
			std::uint64_t slotViolations = 0;           // bound objects whose slots are not alive
			std::string firstProperty, firstFadeNode;
		} defects;
	};
}
