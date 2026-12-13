#pragma once

// The sun candidates: the entries whose every geometry DCLF draws, and their index space.
// A private base of Scene::Coordinator. Its functions are declared in Coordinator.h.

namespace DCLF::Scene
{
	struct CoordinatorCandidates
	{
		ankerl::unordered_dense::set<const RE::NiAVObject*> sunCandidateSet;
		// A signature change bumps the generation.
		ankerl::unordered_dense::map<const RE::NiAVObject*, std::uint64_t> primarySignature;
		std::vector<const RE::NiAVObject*> sunEntriesDirty;
		ankerl::unordered_dense::set<const RE::NiAVObject*> sunEntriesForced;  // candidates whose subtree an attach or detach changed
		std::shared_ptr<const EntrySpace> sunCandidates;
		std::uint32_t sunCandidatesGeneration = 0;
		EntrySpaceTable sunTable;
		std::uint32_t candidateVersions = 0;
	};
}
