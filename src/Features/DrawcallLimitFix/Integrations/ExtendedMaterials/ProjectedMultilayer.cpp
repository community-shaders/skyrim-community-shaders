// Multilayer parallax under a projected material such as snow: a material contributor that keeps both the inner layer and the
// projected normal, which the engine puts in the same slot.

#include "Features/DrawcallLimitFix/Integrations/ExtendedMaterials/ExtendedMaterials.h"
#include "SceneRenderer/Extensions/Materials.h"

#include "Features/ExtendedMaterials.h"
#include "Globals.h"
#include "ShaderCache.h"

#include <cstddef>
#include <cstdint>

namespace DCLF::Integrations::ExtendedMaterials
{
	namespace
	{
		using Technique = SIE::ShaderCache::LightingShaderTechniques;

		constexpr std::uint32_t kProjectedUV = static_cast<std::uint32_t>(SIE::ShaderCache::LightingShaderFlags::ProjectedUV);
		// Lighting.hlsl's slots under PROJECTED_MLP: t8 is the projected normal, and t7 is free outside landscape.
		constexpr std::uint32_t kLayerSlot = 7;
		constexpr std::uint32_t kProjectedNormalSlot = 8;
		constexpr std::uint16_t kLayer = static_cast<std::uint16_t>(offsetof(RE::BSLightingShaderMaterialMultiLayerParallax, layerTexture));
		constexpr std::uint16_t kClampMode = static_cast<std::uint16_t>(offsetof(RE::BSLightingShaderMaterialBase, textureClampMode));

		void Sample(Api::MaterialContributorFrame& a_frame) { a_frame.SetActive(globals::features::extendedMaterials.loaded); }
		bool Covers(const Api::MaterialContributorEvaluation&) { return true; }

		Api::MaterialOutcome Evaluate(Api::MaterialContributorEvaluation& a_evaluation)
		{
			const std::uint32_t pass = a_evaluation.Pass();
			if (!(pass & kProjectedUV) || SIE::ShaderCache::GetLightingTechnique(pass) != Technique::MultilayerParallax)
				return Api::MaterialOutcome::Made;
			a_evaluation.BindTexture(kLayerSlot, a_evaluation.View(kLayer), a_evaluation.At<std::uint32_t>(kClampMode));
			a_evaluation.ClearTexture(kProjectedNormalSlot);
			return Api::MaterialOutcome::Made;
		}
	}

	void InstallProjectedMultilayer(Api::InstallContext& a_context)
	{
		a_context.RegisterMaterialContributor({ .name = "projected multilayer",
			.stage = Api::MaterialStage::After,
			.order = 1,
			.signatureBits = kProjectedUV,
			.sample = &Sample,
			.covers = &Covers,
			.evaluate = &Evaluate });
	}
}
