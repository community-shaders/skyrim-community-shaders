// TruePBR: its material contributor, glints property bits, glints noise frame texture and Lighting pass rules. Capture and derive callbacks are pure.

#include "Features/DrawcallLimitFix/Integrations/TruePBR/TruePBRIntegration.h"
#include "SceneRenderer/Extensions/IntegrationStatus.h"
#include "SceneRenderer/Extensions/ObjectContributors.h"

#include <cstdint>
#include <string_view>

#include "ShaderCache.h"
#include "TruePBR.h"
#include "TruePBR/BSLightingShaderMaterialPBR.h"
#include "TruePBR/BSLightingShaderMaterialPBRLandscape.h"
#include "TruePBR/ORGGlintsNoise.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"

namespace DCLF::Integrations::TruePBR
{
	namespace
	{
		using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
		using LightingFlag = SIE::ShaderCache::LightingShaderFlags;

		constexpr std::uint32_t Bit(LightingFlag a_flag) { return static_cast<std::uint32_t>(a_flag); }

		// CS's pixel split keeps bits 3-5, TruePbr and Deferred. Only the shadow light count in bits 6-8 is dropped.
		constexpr std::uint32_t kPixelKeep = 0x38u;

		// The property capture: the PBR test as CS's GetRenderPasses hook does it, then its glint test: the material's own glint, or for a
		// projected property its material object's (projected snow that glints on a surface that does not).
		std::uint16_t CaptureMaterial(const RE::BSShaderProperty& a_property)
		{
			if (!a_property.flags.any(Flag::kVertexLighting))
				return 0;
			if (IsMaterialOfType<BSLightingShaderMaterialPBRLandscape>(a_property.material))
				return static_cast<const BSLightingShaderMaterialPBRLandscape*>(a_property.material)->HasGlint() ? std::uint16_t(kPbrLandscape | kGlints) : kPbrLandscape;
			if (IsMaterialOfType<BSLightingShaderMaterialPBR>(a_property.material)) {
				const auto& material = *static_cast<const BSLightingShaderMaterialPBR*>(a_property.material);
				const bool glints = material.glintParameters.enabled ||
				                    (a_property.flags.any(Flag::kProjectedUV) && material.projectedMaterialGlintParameters.enabled);
				return glints ? std::uint16_t(kPbrObject | kGlints) : kPbrObject;
			}
			return 0;
		}

		// As TruePBR.cpp's PBRMaterialMatchesTechnique: the engine picks the technique from the property's flags, and TruePBR's
		// SetupMaterial casts the material by the technique.
		bool MatchesTechnique(std::uint32_t a_pass, bool a_landscape)
		{
			using enum SIE::ShaderCache::LightingShaderTechniques;
			const auto technique = static_cast<SIE::ShaderCache::LightingShaderTechniques>((a_pass >> 24) & 0x3f);
			if (technique == MTLand || technique == MTLandLODBlend)
				return a_landscape;
			if (technique == None || technique == TreeAnim)
				return !a_landscape;
			return true;
		}

		// CS's GetRenderPasses hook: PBR swaps Specular for TruePbr, and glint adds AnisoLighting. A non-PBR mesh under a PBR material object is hybrid.
		std::uint32_t DerivePass(std::uint32_t a_pass, const Api::LightingJoinView& a_view)
		{
			const bool landscape = (a_view.contributorBits & kPbrLandscape) != 0;
			const bool isPbr = (a_view.contributorBits & (kPbrObject | kPbrLandscape)) && MatchesTechnique(a_pass, landscape);
			std::uint32_t d = a_pass;
			if (isPbr) {
				d |= Bit(LightingFlag::TruePbr);
				d &= ~Bit(LightingFlag::Specular);
				if (a_view.contributorBits & kGlints)
					d |= Bit(LightingFlag::AnisoLighting);
			} else if ((d & Bit(LightingFlag::ProjectedUV)) && !(a_view.contributorBits & (kPbrObject | kPbrLandscape)) && MaterialObjectOf(a_view) >= 0) {
				// A non-PBR mesh under a PBR material object. Parallax and multilayer techniques use the projection's texture slots themselves.
				using enum SIE::ShaderCache::LightingShaderTechniques;
				const auto technique = static_cast<SIE::ShaderCache::LightingShaderTechniques>((a_pass >> 24) & 0x3f);
				if (technique == None || technique == Glowmap || technique == Envmap || technique == TreeAnim || technique == LODObjects || technique == LODObjectHD)
					d |= ::TruePBR::PassPbrMato;
			}
			return d;
		}

		// The glints noise TruePBR's Prepass binds at t20, made once. Before it exists, the captured view.
		// On the ORG path it is the published texture's export, so commits read it ordered after its fill.
		void* GlintsNoiseView()
		{
			const auto& truePBR = globals::features::truePBR;
			return truePBR.loaded ? truePBR.GlintsNoiseSRV() : nullptr;
		}

		void Install(Api::InstallContext& a_context)
		{
			// Its SetupMaterial replacement around vanilla: its classes, its landscape layers at t80-t91, and the TruePbr pass bit takesPass branches on.
			a_context.RegisterMaterialContributor({ .name = "TruePBR",
				.stage = Api::MaterialStage::Replace,
				.order = 0,
				.textureRegisters = kTextureRegisters,
				.signatureBits = Bit(LightingFlag::TruePbr),
				.materialClass = { .owns = &OwnClass, .bytes = &PBRMaterialBytes, .textureFields = &PBRTextureFields, .vanillaAsBase = true },
				.sample = &SampleFrame,
				.takesPass = &PBRTakesPass,
				.evaluate = &EvaluatePBR });
			a_context.RegisterPropertyBits({ .name = "true pbr", .bits = kGlints | kPbrObject | kPbrLandscape, .capture = &CaptureMaterial });
			a_context.RegisterFrameTexture({ .name = "true pbr glints noise", .textureRegister = kGlintsNoiseRegister, .view = &GlintsNoiseView,
				.capturedWhenNull = true, .graphResources = { ORGGlintsNoise::kNoiseId } });
			// Its hooks' pass changes apply whether or not it is loaded, as their ports always did:
			// the GetRenderPasses swap, the GetPixelTechnique split, and SetupGeometry's raw technique.
			// GetPixelTechnique moves the hybrid bit: in a pixel descriptor its place is Deferred's.
			a_context.RegisterLightingPassRules({ .pixelKeep = kPixelKeep,
				.pixelMoveFrom = ::TruePBR::PassPbrMato,
				.pixelMoveTo = Bit(LightingFlag::PbrMato),
				.rawWhen = Bit(LightingFlag::TruePbr),
				.rawSet = Bit(LightingFlag::AmbientSpecular),
				.rawFlip = Bit(LightingFlag::AnisoLighting),
				.derivePass = &DerivePass });
			InstallMaterialObjects(a_context);
		}
	}

	Api::Feature Integration()
	{
		return { .name = "true pbr", .install = &Install, .status = [] { return FeatureStatus(globals::features::truePBR); } };
	}
}
