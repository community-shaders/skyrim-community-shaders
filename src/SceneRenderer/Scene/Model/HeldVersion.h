#pragma once

// The named holds on a scene version (Snapshot/VersionHolds.h). A member that keeps a version's tables or its retirement node past a frame is
// one of these, so a leak's report can name it.

#include "Snapshot/VersionHolds.h"

#include <memory>

namespace SceneRenderer
{
	struct SceneTables;
	::Snapshot::VersionHolds::Record* HoldsOf(const SceneTables& a_tables);

	/** @brief A version's node in the retirement chain: what was retired after it is freed once no version up to it is held. */
	struct RetirementNode
	{
		std::shared_ptr<const void> node;
		::Snapshot::VersionHolds::Record* holds = nullptr;
	};
	inline ::Snapshot::VersionHolds::Record* HoldsOf(const RetirementNode& a_node) { return a_node.holds; }

	template <::Snapshot::VersionHolds::SiteName Site>
	using HeldTables = ::Snapshot::VersionHolds::Held<SceneTables, Site>;
	template <::Snapshot::VersionHolds::SiteName Site>
	using HeldRetirement = ::Snapshot::VersionHolds::Held<RetirementNode, Site>;
}
