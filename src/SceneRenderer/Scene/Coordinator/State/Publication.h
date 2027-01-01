#pragma once

#include <optional>
#include <variant>

#include <ORGModuleServices/Async/ReplayPool.h>

#include "SceneRenderer/Scene/Model/Publication.h"
#include "SceneRenderer/Scene/Model/Tables.h"

// The pooled table snapshots and their replay, and the publication's sequence, commit and claims.

namespace SceneRenderer::Scene
{
	struct CoordinatorPublication
	{
		std::vector<std::shared_ptr<const void>> retiredImports;  // into the next publication's deltas
		// A snapshot is copied whole when it is made and replayed from the tables' logs afterwards. The geometry columns stay the lane's, since a
		// dropped lease must be let go there.
		struct TablesTraits
		{
			using Payload = std::monostate;
			using Spare = org::async::ReplaySpare;
			static void CatchUp(SceneTables& a_snapshot, const SceneTables& a_source, Spare& a_spare);
		};
		using TablesPool = org::async::ReplayPool<SceneTables, TablesTraits>;
		std::optional<TablesPool> tablesPool{ std::in_place };  // made anew at a world's end
		std::shared_ptr<SceneTables> publishedTables;
		std::shared_ptr<const RetirementNode> publishedRetirement;
		using PublicationDeltas = SceneRenderer::PublicationDeltas;
		std::uint64_t publicationSequence = 0;
		std::shared_ptr<const SetSnapshot> publicationClaims;
	};
}
