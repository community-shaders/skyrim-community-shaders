#include "Features/DrawcallLimitFix/Integrations/TruePBR/TruePBRIntegration.h"
#include "Features/DrawcallLimitFix/Integrations/IntegrationList.h"
#include "SceneRenderer/Extensions/IntegrationStatus.h"
#include "SceneRenderer/Extensions/ObjectContributors.h"

#include <cstdint>
#include <string_view>

#include "ShaderCache.h"
#include "TruePBR.h"
#include "TruePBR/BSLightingShaderMaterialPBR.h"
#include "TruePBR/BSLightingShaderMaterialPBRLandscape.h"

namespace DCLF::Integrations::TruePBR
{
	namespace
	{
		using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
		using LightingFlag = SIE::ShaderCache::LightingShaderFlags;

		constexpr std::uint32_t Bit(LightingFlag a_flag) { return static_cast<std::uint32_t>(a_flag); }

		// CS's pixel split keeps bits 3-5, TruePbr and Deferred. Only the shadow light count in bits 6-8 is dropped.
		constexpr std::uint32_t kPixelKeep = 0x38u;
		static_assert((kPixelKeep & ~Extensions::kLightingPixelSplitBits) == 0);

		// The GetPixelTechnique split and SetupGeometry's raw technique. GetPixelTechnique moves the hybrid bit, because its place in a
		// pixel descriptor is Deferred's.
		constexpr Api::LightingPassRules kPassRules{ .pixelKeep = kPixelKeep,
			.pixelMoveFrom = ::TruePBR::PassPbrMato,
			.pixelMoveTo = Bit(LightingFlag::PbrMato),
			.rawWhen = Bit(LightingFlag::TruePbr),
			.rawSet = Bit(LightingFlag::AmbientSpecular),
			.rawFlip = Bit(LightingFlag::AnisoLighting) };

		// A projected property also glints by its material object, such as snow that glints on a surface that does not.
		std::uint16_t CaptureMaterial(const RE::BSShaderProperty& a_property, const RE::BSShaderMaterial* a_material)
		{
			if (!a_property.flags.any(Flag::kVertexLighting))
				return 0;
			if (IsMaterialOfType<BSLightingShaderMaterialPBRLandscape>(a_material))
				return static_cast<const BSLightingShaderMaterialPBRLandscape*>(a_material)->HasGlint() ? std::uint16_t(kPbrLandscape | kGlints) : kPbrLandscape;
			if (IsMaterialOfType<BSLightingShaderMaterialPBR>(a_material)) {
				const auto& material = *static_cast<const BSLightingShaderMaterialPBR*>(a_material);
				const bool glints = material.glintParameters.enabled ||
				                    (a_property.flags.any(Flag::kProjectedUV) && material.projectedMaterialGlintParameters.enabled);
				return glints ? std::uint16_t(kPbrObject | kGlints) : kPbrObject;
			}
			return 0;
		}

		// The engine picks the technique from the property's flags.
		bool MatchesTechnique(std::uint32_t a_pass, bool a_landscape)
		{
			using enum SIE::ShaderCache::LightingShaderTechniques;
			const auto technique = SIE::ShaderCache::GetLightingTechnique(a_pass);
			if (technique == MTLand || technique == MTLandLODBlend)
				return a_landscape;
			if (technique == None || technique == TreeAnim)
				return !a_landscape;
			return true;
		}

		void Install(Api::InstallContext& a_context)
		{
			a_context.RegisterMaterialContributor({ .name = "TruePBR",
				.stage = Api::MaterialStage::Replace,
				.order = 0,
				.textureRegisters = kTextureRegisters,
				.materialClass = { .owns = &OwnClass, .bytes = &PBRMaterialBytes, .textureFields = &PBRTextureFields, .vanillaAsBase = true },
				.sample = &SampleFrame,
				.takesPass = &PBRTakesPass,
				.evaluate = &EvaluatePBR });
			a_context.RegisterPropertyBits({ .name = "true pbr", .bits = kGlints | kPbrObject | kPbrLandscape, .capture = &CaptureMaterial });
			a_context.RegisterFrameTexture({ .name = "true pbr glints noise", .textureRegister = 20, .graphResources = { ::TruePBR::kGlintsNoiseId }, .facesGraphResources = { ::TruePBR::kGlintsNoiseId } });
			InstallMaterialObjects(a_context);
		}
	}

	Api::Feature Integration()
	{
		return { .name = "true pbr", .install = &Install, .status = [] { return FeatureStatus(globals::features::truePBR); } };
	}
}

namespace SceneRenderer::Api
{
	const LightingPassRules& LightingPassRule() { return DCLF::Integrations::TruePBR::kPassRules; }

	// PBR swaps Specular for TruePbr, and glint adds AnisoLighting.
	std::uint32_t DeriveLightingPass(std::uint32_t a_pass, const LightingJoinView& a_view)
	{
		using namespace DCLF::Integrations::TruePBR;
		if (a_view.contributorBits & (kPbrObject | kPbrLandscape)) {
			if (!MatchesTechnique(a_pass, (a_view.contributorBits & kPbrLandscape) != 0))
				return a_pass;
			const auto pass = (a_pass | Bit(LightingFlag::TruePbr)) & ~Bit(LightingFlag::Specular);
			return a_view.contributorBits & kGlints ? pass | Bit(LightingFlag::AnisoLighting) : pass;
		}
		if (!(a_pass & Bit(LightingFlag::ProjectedUV)) || MaterialObjectOf(a_view) < 0)
			return a_pass;
		// A non-PBR mesh under a PBR material object. Parallax and multilayer techniques use the projection's texture slots themselves.
		using enum SIE::ShaderCache::LightingShaderTechniques;
		const auto technique = SIE::ShaderCache::GetLightingTechnique(a_pass);
		const bool projects = technique == None || technique == Glowmap || technique == Envmap || technique == TreeAnim || technique == LODObjects || technique == LODObjectHD;
		return projects ? a_pass | ::TruePBR::PassPbrMato : a_pass;
	}
}
