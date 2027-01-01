#pragma once

#include "SceneRenderer/Scene/Channels.h"
#include "SceneRenderer/Scene/Coordinator/State/Tracked.h"

// The category nodes, the portal graphs' roots and the CategoryRoot views' roots.

namespace SceneRenderer::Scene
{
	struct CoordinatorCategories
	{
		std::shared_ptr<const CategoryCapture> categoryTaken;
		std::uint64_t categoryPinsGeneration = 0;  // the newest capture whose pins went into a batch
		ankerl::unordered_dense::set<RE::NiNode*> categoryNodes;
		// Portal graphs' parentless roots, by their graph's shared portal node, held while listed.
		struct AlwaysRenderRoot
		{
			RE::NiPointer<RE::NiAVObject> root;  // null for an unheld root
			RE::NiNode* category = nullptr;
			RE::NiAVObject* object = nullptr;  // only a key for an unheld root
		};
		ankerl::unordered_dense::map<const RE::NiAVObject*, AlwaysRenderRoot> alwaysRenderRoots;
		// The first-person root's kHidden is view-scoped, since Main::Draw shows it only for first person. ClassifyFrame stops before it.
		std::array<const RE::NiNode*, Extensions::kViewSets> viewRoots{};
		CoordinatorTracked::TrackSource addSource = CoordinatorTracked::TrackSource::AttachEvent;
	};
}
