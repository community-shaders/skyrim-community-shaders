// What Extended Materials puts into a mesh material's record: the inner layer of a multilayer parallax material under a projected one such
// as snow, and the height map of each material it displaces, so its row gets the texture's height bounds (HeightBounds) and
// Lighting.hlsl traces through them.

#include "EnginePorts/Textures/HeightBounds.h"
#include "Features/DrawcallLimitFix/Integrations/ExtendedMaterials/ExtendedMaterials.h"
#include "SceneRenderer/Extensions/Materials.h"

#include "Features/ExtendedMaterials.h"
#include "Globals.h"
#include "ShaderCache.h"

#include <cstddef>
#include <cstdint>
#include <string>

namespace DCLF::Integrations::ExtendedMaterials
{
	namespace
	{
		using Technique = SIE::ShaderCache::LightingShaderTechniques;

		constexpr std::uint32_t kTruePbr = static_cast<std::uint32_t>(SIE::ShaderCache::LightingShaderFlags::TruePbr);
		// Lighting.hlsl's slots, and the channel it takes the height from.
		constexpr std::uint32_t kParallaxSlot = 3, kDisplacementSlot = 4, kEnvironmentMaskSlot = 5;
		constexpr std::uint32_t kRed = 0, kAlpha = 3;

		constexpr std::uint32_t kProjectedUV = static_cast<std::uint32_t>(SIE::ShaderCache::LightingShaderFlags::ProjectedUV);
		// Lighting.hlsl's slots under PROJECTED_MLP: t8 is the projected normal, and t7 is free outside landscape.
		constexpr std::uint32_t kLayerSlot = 7;
		constexpr std::uint32_t kProjectedNormalSlot = 8;
		constexpr std::uint16_t kLayer = static_cast<std::uint16_t>(offsetof(RE::BSLightingShaderMaterialMultiLayerParallax, layerTexture));
		constexpr std::uint16_t kClampMode = static_cast<std::uint16_t>(offsetof(RE::BSLightingShaderMaterialBase, textureClampMode));

		// Whether bounds are built follows the settings in ExtendedMaterials::EarlyPrepass, so a record does not depend on them.
		void Sample(Api::MaterialContributorFrame& a_frame) { a_frame.SetActive(globals::features::extendedMaterials.loaded); }

		Api::MaterialOutcome Evaluate(Api::MaterialContributorEvaluation& a_evaluation)
		{
			// Land blends several height maps, each traced without bounds.
			const auto technique = SIE::ShaderCache::GetLightingTechnique(a_evaluation.Pass());
			if (technique == Technique::MTLand || technique == Technique::MTLandLODBlend)
				return Api::MaterialOutcome::Made;
			// The engine puts the inner layer and the projected normal in the same slot, and the shader needs both.
			if (technique == Technique::MultilayerParallax && (a_evaluation.Pass() & kProjectedUV)) {
				a_evaluation.BindTexture(kLayerSlot, a_evaluation.View(kLayer), a_evaluation.At<std::uint32_t>(kClampMode));
				a_evaluation.ClearTexture(kProjectedNormalSlot);
			}
			if (a_evaluation.Pass() & kTruePbr) {
				a_evaluation.SetHeightSource(kDisplacementSlot, kRed);
				return Api::MaterialOutcome::Made;
			}
			// A material's feature has its technique's number.
			switch (static_cast<Technique>(a_evaluation.Feature())) {
			case Technique::Parallax:
			case Technique::ParallaxOcc:
				a_evaluation.SetHeightSource(kParallaxSlot, kRed);
				break;
			case Technique::Envmap:
			case Technique::MultilayerParallax:
			case Technique::Eye:
				// A complex material keeps its height in the mask's alpha.
				a_evaluation.SetHeightSource(kEnvironmentMaskSlot, kAlpha);
				break;
			default:
				break;
			}
			return Api::MaterialOutcome::Made;
		}

		void HeightBoundsLines(std::string& a_text)
		{
			if (globals::features::extendedMaterials.loaded)
				a_text += "[DCLF] parallax height bounds: " + DCLF::HeightBounds::Get().Describe() + "\n";
		}
	}

	void InstallParallaxMaterials(Api::InstallContext& a_context)
	{
		a_context.RegisterMaterialContributor({ .name = "parallax materials",
			.stage = Api::MaterialStage::After,
			.order = 1,
			.sample = &Sample,
			.evaluate = &Evaluate });
		a_context.RegisterReportLines({ .name = "parallax height bounds", .text = &HeightBoundsLines });
	}
}
