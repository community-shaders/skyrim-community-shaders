#pragma once

#include "SceneRenderer/Scene/EntryRoots.h"

// The entries whose roots get a verdict (Eligibility::Candidate).

namespace SceneRenderer::Scene
{
	struct CoordinatorEntryRoots
	{
		// Each is held while it is one, and handed back once no new publication names it.
		ankerl::unordered_dense::map<const RE::NiAVObject*, RE::NiPointer<RE::NiAVObject>> judgedRoots;
		std::vector<const RE::NiAVObject*> entriesDirty;
		std::shared_ptr<const EntryRoots> entryRoots;
		std::uint32_t entryRootsGeneration = 0;
	};
}
