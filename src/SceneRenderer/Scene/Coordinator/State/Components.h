#pragma once

// The features' coordinator components, the root marks and the commit's vetoes.

namespace SceneRenderer::Scene
{
	struct CoordinatorComponents
	{
		std::vector<std::shared_ptr<void>> components;
		std::vector<std::vector<FadeSeedItem>> componentSeedRequests;
		std::vector<std::vector<std::shared_ptr<const void>>> componentDeltaRequests;
		// Written only while the mirror's events are applied, never while adds prepare, since the prepares read it.
		struct RootMark
		{
			Api::Mark mark;
			bool ownHide = false;
		};
		ankerl::unordered_dense::map<const void*, RootMark> rootMarks;

		ankerl::unordered_dense::set<const RE::BSGeometry*> vetoed;  // every entry with a veto, for the claims
		std::vector<Api::ObservedState> observedSlots;
		std::vector<std::uint32_t> requeued;
		std::vector<std::uint8_t> componentCommitLive;
		// During the settle, a veto dropped from Observe applies the observed phases, one dropped from Hold none.
		bool settling = false;
		std::vector<std::pair<std::uint32_t, std::uint8_t>> settleApply;
	};
}
