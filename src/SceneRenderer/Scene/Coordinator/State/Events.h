#pragma once

// Changed properties and nodes, and the switches' selections.

namespace SceneRenderer::Scene
{
	struct CoordinatorEvents
	{
		std::vector<const void*> propertyChanged;
		std::vector<RE::NiPointer<RE::NiAVObject>> nodeChanged;
		ankerl::unordered_dense::set<const void*> switchesSelected;  // SceneMirror::TakeSwitchesSelected, for the next walk. Keys only
	};
}
