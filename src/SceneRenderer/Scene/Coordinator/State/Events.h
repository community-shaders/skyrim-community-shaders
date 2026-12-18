#pragma once

// The structural events: properties and nodes changed, the switches' selections, and the entries' drawn ranges.
// A private base of Scene::Coordinator. Its functions are declared in Coordinator.h.

namespace SceneRenderer::Scene
{
	struct CoordinatorEvents
	{
		// Drawn index ranges of each ranged entry, such as object LOD's. Set from the attach's capture, then by its component.
		ankerl::unordered_dense::map<const RE::BSGeometry*, std::vector<Api::EntryRange>> entryRanges;
		std::vector<const void*> propertyChanged;
		std::vector<RE::NiPointer<RE::NiAVObject>> nodeChanged;
		ankerl::unordered_dense::set<const void*> switchesSelected;  // SceneMirror::TakeSwitchesSelected, for the next walk. Keys only
		// switchResync means EntryOwnership must read them all.
		std::vector<const RE::NiAVObject*> switchesApplied;
		bool switchResync = true;
	};
}
