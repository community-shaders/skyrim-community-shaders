#pragma once

#include "SceneRenderer/Gpu/Pipelines/DrawPipelines.h"
#include "SceneRenderer/Scene/Coordinator/MaterialBindings.h"
#include "SceneRenderer/Scene/Coordinator/SharedBindings.h"

// The material and shared texture bindings, and the lookups they write.

namespace SceneRenderer::Scene
{
	struct CoordinatorBindings
	{
		MaterialBindings materialBindings;
		SharedBindings sharedBindings;
		// Resolved before each commit and publication. The frame sees only a publication's copy.
		Lookups lookups;
		LookupsResolveState lookupsResolve;
		std::shared_ptr<const PipelineCatalog> lookupsCatalog;  // last resolved against
		std::shared_ptr<const Lookups> publishedLookups;
		std::shared_ptr<const PipelineCatalog> publishedCatalog;
		Lookups::Key publishedLookupsKey{};
		// Texture imports requested during a load, so the bindings made after it find them in the import registry.
		struct LoadPrewarm
		{
			DCLF::GpuTextures::Replies replies;
			ankerl::unordered_dense::set<const void*> asked;
			std::vector<std::shared_ptr<const void>> held;
			std::uint64_t cookie = 1;
			std::uint64_t requested = 0, imported = 0, givenUp = 0;
		};
		LoadPrewarm loadPrewarm;
	};
}
