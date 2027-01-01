#pragma once

#include "SceneRenderer/Api/CoordinatorComponents.h"
#include "SceneRenderer/Shading/LightingDescriptors.h"

// The attached subtrees' prepares and merges and their fan-out.

namespace SceneRenderer::Scene
{
	struct CoordinatorAttach
	{
		enum class SubtreeSource : std::uint8_t
		{
			AttachEvent,
			CategoryWalk,
		};
		/** @brief Prepares run on any thread, since the mirror and batchPins are frozen while they do. The merge runs in event order. */
		struct HeldKeys
		{
			const void* property = nullptr;
			const void* layer = nullptr;
			const void* fadeNode = nullptr;
			RE::NiRefObject* propertyPin = nullptr;
			RE::NiRefObject* layerPin = nullptr;
			RE::NiRefObject* fadeNodePin = nullptr;
		};
		/** @brief What AddGeometry reads, so the merge only stores. */
		struct GeometryPrep
		{
			RE::BSGeometry* geometry = nullptr;
			Ineligible reason = Ineligible::None;               // what the nodes up to the category node make of it
			const RE::TESObjectREFR* ownerReference = nullptr;  // the actor (Extensions::ActorOwned), or null
			const void* ancestorKey = nullptr;
			const RE::NiNode* source = nullptr;  // its entry class's held parent, such as a face shape's head (EntryRule::holdsParent)
			bool mirrored = false;
			const void* sunEntry = nullptr;
			RE::NiRefObject* geometryPin = nullptr;
			RE::NiRefObject* sourcePin = nullptr;
			HeldKeys held;
			const RE::TESObjectREFR* sunEntryReference = nullptr;
			Api::Mark mark;
		};
		struct SubtreePrep
		{
			RE::NiAVObject* root = nullptr;
			SubtreeSource source = SubtreeSource::AttachEvent;
			RE::NiNode* category = nullptr;
			bool unmirrored = false;  // FindCategoryNode found a record missing
			std::vector<GeometryPrep> geometries;
		};
		// Roots. A root has one to hundreds of geometries.
		static constexpr std::size_t kSubtreeGrain = 4;
		static constexpr std::size_t kSubtreeFanoutMin = 16;
		// Geometries. Lets a few large attaches use the pool below kSubtreeFanoutMin roots.
		static constexpr std::size_t kGeometryGrain = 32;
		static constexpr std::size_t kGeometryFanoutMin = 64;
		std::vector<SubtreePrep> subtreePreps;
		std::vector<std::pair<std::uint32_t, std::uint32_t>> subtreeGeometryIndex;  // PrepareSubtrees' scratch: (prep, geometry)
	};
}
