#pragma once

#include <optional>

#include "SceneRenderer/EngineAccess/Capture/ChangeOrder.h"
#include "SceneRenderer/Shading/MaterialPort.h"
#include "SceneRenderer/Shading/MaterialWrites.h"

// The held material captures, their evaluations, and the records to write again.

namespace SceneRenderer::Scene
{
	struct CoordinatorMaterials
	{
		/** @brief The newest capture, held while a mirror property names the material (LetGoUnnamedMaterials). */
		struct HeldMaterial
		{
			std::unique_ptr<MaterialPort::HeldSnapshot> held;
			bool listed = false;  // on materialsCaptured
		};
		ankerl::unordered_dense::map<const RE::BSShaderMaterial*, HeldMaterial> materialSnapshots;
		// Let go once every event numbered before their captures is applied.
		ankerl::unordered_dense::set<const RE::BSShaderMaterial*> materialsUnnamed;
		std::uint64_t materialCaptureFloor = 0;                                // every capture numbered below it was taken
		ChangeOrder::LateValues<MaterialWrites::TextureLoaded> textureLoaded;  // kept while an older capture may still come
		struct MaterialEvaluation
		{
			MaterialRecord record;
			bool made = false;  // false: a class the port does not cover
			bool same = false;  // equal to the slot's record
		};
		static constexpr std::uint32_t kNoMaterialSlot = ~0u;
		struct MaterialRewriteItem
		{
			const RE::BSShaderMaterial* material = nullptr;
			const MaterialPort::MaterialSnapshot* snapshot = nullptr;
			std::uint32_t slot = 0;
		};
		std::vector<MaterialRewriteItem> materialRewriteItems;
		std::vector<MaterialEvaluation> materialRewriteResults;
		// A (material, pass) that joins key and no slot holds, evaluated once before the merges.
		struct JoinMaterialItem
		{
			const MaterialPort::MaterialSnapshot* snapshot = nullptr;
			std::uint32_t pass = 0;
		};
		std::vector<JoinMaterialItem> joinMaterialItems;
		std::vector<MaterialEvaluation> joinMaterialResults;
		ankerl::unordered_dense::map<std::pair<const RE::BSShaderMaterial*, std::uint32_t>, std::uint32_t> joinMaterialPrepared;
		std::vector<const RE::BSShaderMaterial*> materialsCaptured;
		std::vector<const RE::BSShaderMaterial*> materialRewritesPending;
		// The frame inputs the records were made with.
		std::optional<MaterialPort::FrameComponentsWitness> materialsMadeFor;
		// Joined materials without a capture, each noted once as a miss until one arrives.
		ankerl::unordered_dense::set<const RE::BSShaderMaterial*> materialMissNoted;
		// Joins whose material the port did not cover, such as a face material still without its tint map. The material's next capture with
		// other fields binds them again.
		ankerl::unordered_dense::map<const RE::BSShaderMaterial*, std::vector<std::uint32_t>> materialUncoveredJoins;
	};
}
