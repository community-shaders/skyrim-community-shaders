#pragma once

#include "Features/DrawcallLimitFix/Features/TreeWind/TreeWind.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Extensions/TableFamilies.h"

#include <cstdint>

namespace SceneRenderer
{
	struct SceneTables;
}

namespace DCLF::Features::TreeWind
{
	/** @brief A slot per tree node. Each slot's generation is its row tag. */
	struct TreeTables
	{
		std::uint32_t rows = 0;
		std::uint32_t generations = 0;  // the newest listing's, never taken back
	};

	Api::TableFamilyId TreeFamilyId();
	/** @brief Empty ones before the coordinator first wrote them. */
	const TreeTables& TreesOf(const SceneTables& a_tables);
}
