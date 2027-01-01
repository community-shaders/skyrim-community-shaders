#pragma once

#include "SceneRenderer/Scene/Model/SceneMirror.h"

// The scene mirror and the batch's pins.

namespace SceneRenderer::Scene
{
	struct CoordinatorMirror
	{
		std::vector<SceneMirror::Prepared> mirrorPreps;
		static constexpr std::size_t kMirrorFanoutRecords = 256;
		/** @brief Valid while the batch is applied. */
		ankerl::unordered_dense::map<const void*, RE::NiRefObject*> batchPins;
		// A pin of every object the mirror records that an attach or a leaf update brought, released only when the mirror lets go of the record, so
		// a key cannot name a newer object at the same address. The category walks take their references from here, since a cell's content
		// attaches before its nodes join the category set, and the worldspace's LOD stays attached over a world's end.
		ankerl::unordered_dense::map<const void*, RE::NiPointer<RE::NiRefObject>> recordPins;
		// Held from the attach's pin until the mirror lets go of the record (ListSwitchCatchUps).
		ankerl::unordered_dense::map<const void*, RE::NiPointer<RE::NiAVObject>> worldSwitches;
		// Open while TrackAppearedCategories walks, the only reader of the record pins through PinOf. Elsewhere only the batch's own pins rule
		// out that a key names an object that has since moved.
		bool categoryWalkOpen = false;
		/** @brief Waits for the parent's record (ResolveUnparented). */
		struct Unparented
		{
			RE::NiPointer<RE::NiAVObject> root;
			const void* parent = nullptr;
			std::vector<const void*> ancestors;
			std::uint64_t sequence = 0, round = 0;
		};
		std::vector<Unparented> unparented;
		SceneMirror mirror;
	};
}
