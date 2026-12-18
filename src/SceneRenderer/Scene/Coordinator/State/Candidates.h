#pragma once

// The entry candidates: the entries whose every geometry DCLF draws, and their index space.
// A private base of Scene::Coordinator. Its functions are declared in Coordinator.h.

namespace SceneRenderer::Scene
{
	struct CoordinatorCandidates
	{
		ankerl::unordered_dense::set<const RE::NiAVObject*> entryCandidateSet;
		// A signature change bumps the generation.
		ankerl::unordered_dense::map<const RE::NiAVObject*, std::uint64_t> ownSignature;
		std::vector<const RE::NiAVObject*> entriesDirty;
		ankerl::unordered_dense::set<const RE::NiAVObject*> entriesForced;  // candidates whose subtree an attach or detach changed
		std::shared_ptr<const EntrySpace> entryCandidates;
		std::uint32_t entryCandidatesGeneration = 0;
		EntrySpaceTable entryTable;
		std::uint32_t candidateVersions = 0;
	};
}
