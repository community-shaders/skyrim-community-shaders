// Terrain Helper's material contributor: TerrainHelper::BSLightingShader_SetupMaterial from the material's capture.

#include "Features/DrawcallLimitFix/Integrations/TerrainHelper/TerrainHelper.h"
#include "SceneRenderer/Extensions/IntegrationStatus.h"
#include "SceneRenderer/Extensions/Materials.h"
#include "SceneRenderer/Shading/MaterialHookFrame.h"

#include "Features/TerrainHelper.h"
#include "Globals.h"
#include "State.h"

#include <cstdint>
#include <memory>
#include <span>
#include <tuple>

namespace DCLF::Integrations::TerrainHelper
{
	namespace
	{
		using Slots = ::TerrainHelper::ExtendedSlots;

		static_assert(kTextureRegisters.size() == std::tuple_size_v<decltype(Slots::parallax)>);
		static_assert(kAnyLayerFlag == static_cast<std::uint32_t>(::State::ExtraFeatureDescriptors::THLandHasDisplacement));

		// Any thread. TruePBR's land has height maps of its own, and is captured without this.
		std::shared_ptr<const void> CaptureTextures(const RE::BSShaderMaterial& a_material, std::span<const void*> a_out)
		{
			const auto feature = a_material.GetFeature();
			if (feature != RE::BSShaderMaterial::Feature::kMultiTexLand && feature != RE::BSShaderMaterial::Feature::kMultiTexLandLODBlend)
				return nullptr;
			auto slots = globals::features::terrainHelper.SlotsOf(a_material.hashKey);
			if (!slots)
				return nullptr;
			for (std::size_t layer = 0; layer < a_out.size(); ++layer)
				a_out[layer] = slots->parallax[layer].get();
			return slots;
		}

		void Sample(Api::MaterialContributorFrame& a_frame)
		{
			const auto& helper = globals::features::terrainHelper;
			a_frame.SetActive(helper.loaded && helper.enabled);
		}

		bool Covers(const Api::MaterialContributorEvaluation&) { return true; }

		// A layer whose texture set names no height map has none, or the engine's default normal map. One still loading has no view yet:
		// its load captures the material again.
		Api::MaterialOutcome Evaluate(Api::MaterialContributorEvaluation& a_evaluation)
		{
			std::uint32_t flags = 0;
			for (std::uint32_t layer = 0; layer < kTextureRegisters.size(); ++layer) {
				const void* texture = a_evaluation.OwnTexture(layer);
				auto* view = a_evaluation.OwnView(layer);
				if (!view || texture == a_evaluation.hook.defaultNormalMap)
					continue;
				a_evaluation.FeatureTexture(layer, view);
				flags |= (kFirstLayerFlag << layer) | kAnyLayerFlag;
			}
			a_evaluation.SetFeatureFlags(flags);
			return Api::MaterialOutcome::Made;
		}

		void Install(Api::InstallContext& a_context)
		{
			a_context.RegisterMaterialContributor({ .name = "Terrain Helper",
				.stage = Api::MaterialStage::After,
				.order = 2,
				.textureRegisters = kTextureRegisters,
				.textures = &CaptureTextures,
				.sample = &Sample,
				.covers = &Covers,
				.evaluate = &Evaluate });
		}
	}

	Api::Feature Integration()
	{
		return { .name = "terrain helper", .install = &Install, .status = [] { return FeatureStatus(globals::features::terrainHelper); } };
	}
}
