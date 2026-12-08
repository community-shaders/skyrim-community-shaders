// The particle shader material port. Its "material" is the BSParticleShaderProperty itself (MaterialPortRules::propertySnapshot):
// the property holds the technique, the textures and the values the draw reads. The values the engine animates every update (colours,
// fVars, alpha) come from the geometry's snapshot through its palette block header, so the record holds only the textures.

#include "Features/DrawcallLimitFix/Features/ParticleShader/ParticleShader.h"
#include "Features/DrawcallLimitFix/Core/Engine/Capture/SceneCapture.h"
#include "Features/DrawcallLimitFix/Core/Extensions/MaterialPorts.h"
#include "Features/DrawcallLimitFix/Core/Extensions/ObjectContributors.h"
#include "Features/DrawcallLimitFix/Core/Shading/LightingConstants.h"
#include "Features/DrawcallLimitFix/Core/Shading/LightingDescriptors.h"
#include "RenderGraph/Fatal.h"

#include <algorithm>
#include <iterator>

namespace DCLF::Features::ParticleShader
{
	namespace
	{
		using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
		constexpr std::uint64_t Bit(Flag a_flag) { return static_cast<std::uint64_t>(a_flag); }

		// The property bytes the port snapshots: all of BSParticleShaderProperty.
		constexpr std::uint32_t kPropertyBytes = 0x198;
		constexpr std::uint16_t kTextureFields[] = { kSourceTexture, kGreyscaleTexture };

		// The engine's sampler filters for these draws (address mode 0 on both): t0 the texture, t1 the greyscale palette.
		constexpr std::uint32_t kFilterTexture = 2, kFilterPalette = 1;

		void CaptureParticleShader(const Api::MaterialPortCapture& a_capture)
		{
			a_capture.feature = TechniqueBitsOf(&a_capture.property) | kFeatureCaptured;
			const auto* bytes = reinterpret_cast<const std::byte*>(&a_capture.property);
			if (*reinterpret_cast<const void* const*>(bytes + kEmitter))
				a_capture.feature |= kFeatureEmitter;
		}

		void DeriveParticleShader(Api::MaterialPortDerivation& a_derivation)
		{
			const auto& property = a_derivation.property;
			// Rain and snow (a property with an emitter) stay with the precipitation family.
			if (!(property.feature & kFeatureCaptured) || (property.feature & kFeatureEmitter)) {
				a_derivation.reason = Ineligible::NotLightingShader;
				return;
			}
			// The engine draws them in the grouped alphas, after its blended draw: DCLF's forward epoch.
			if (!Extensions::ObjectClassOn(Api::ObjectClass::Forward)) {
				a_derivation.reason = Ineligible::AlphaBlend;
				return;
			}
			// The Particle shader's descriptor is its technique, 0-3 (ShaderCache's Particle techniques).
			const std::uint32_t technique = property.feature & kFeatureTechnique;
			auto& out = *a_derivation.out;
			out = {};
			out.port = kMaterialKindParticleShader;
			out.technique = 0;
			out.pass = technique;
			out.derivedPass = technique;
			out.rawVertex = technique;
			out.rawPixel = technique;
			out.vertex = technique;
			out.pixel = technique;
			out.forward = true;
			out.forwardBlendMode = a_derivation.leaf.AlphaBlending() ? AlphaBlendModeOf(*a_derivation.leaf.alpha) : 0u;
			out.forwardDepthTest = (property.flags & Bit(Flag::kZBufferTest)) != 0;
			out.forwardDepthWrite = (property.flags & Bit(Flag::kZBufferWrite)) != 0;
			// The engine culls back faces (cull index 1), but its quads face the camera, so both faces draw the same. DCLF's quad pattern
			// does not claim the engine's winding.
			out.twoSided = true;
			a_derivation.reason = Ineligible::None;
		}

		// Returns false for a greyscale technique without a palette, which the engine would draw with no t1.
		bool EvaluateParticleShader(Api::MaterialPortEvaluation& a_port)
		{
			if (a_port.Port() != kMaterialKindParticleShader || a_port.Size() < kPropertyBytes)
				return false;
			const std::uint32_t technique = a_port.passDescriptor & kFeatureTechnique;
			if (technique && !a_port.HasTexture(kGreyscaleTexture))
				return false;
			a_port.ResetRecord(kMaterialKindParticleShader);
			a_port.SetFilterMode(0, kFilterTexture);
			if (a_port.HasTexture(kSourceTexture))
				a_port.BindTexture(0, a_port.View(kSourceTexture), 0);
			if (technique) {
				a_port.BindTexture(1, a_port.View(kGreyscaleTexture), 0);
				a_port.SetFilterMode(1, kFilterPalette);
			}
			return true;
		}

		void SampleParticleShading(Api::MaterialPortShading& a_shading)
		{
			// BSParticleShader writes no MaterialData or EmitColor.
			auto& row = a_shading.out;
			row.shading = {};
			row.written = 0;
			row.padding = 0u;
			std::fill(std::begin(row.featureBlock), std::end(row.featureBlock), 0.0f);
		}
	}

	std::uint32_t TechniqueBitsOf(const void* a_property)
	{
		const auto* bytes = static_cast<const std::byte*>(a_property);
		return (bytes[kGreyscaleToColor] != std::byte{ 0 } ? 1u : 0u) | (bytes[kGreyscaleToAlpha] != std::byte{ 0 } ? 2u : 0u);
	}

	void RegisterPort(Api::InstallContext& a_context)
	{
		static const Api::MaterialPortContribution port{
			.name = "particle-shader",
			.shaderType = static_cast<std::uint8_t>(RE::BSShader::Type::Particle),
			.objectClass = Api::ObjectClass::ParticleShader,
			.propertyRtti = []() -> const void* { return REL::Relocation<const RE::NiRTTI*>{ RE::BSParticleShaderProperty::Ni_RTTI }.get(); },
			.materialVtable = []() -> const void* { return reinterpret_cast<const void*>(RE::VTABLE_BSParticleShaderProperty[0].address()); },
			.materialBytes = kPropertyBytes,
			.textureFields = kTextureFields,
			.rules = { .techniqueRows = false, .rawPermutation = true, .signatureComponents = false, .particleGeometry = true, .propertySnapshot = true },
			.capture = &CaptureParticleShader,
			.derive = &DeriveParticleShader,
			.evaluate = &EvaluateParticleShader,
			.shading = &SampleParticleShading,
		};
		if (a_context.RegisterMaterialPort(port) != kMaterialKindParticleShader)
			::RenderGraph::Fatal("Drawcall Limit Fix", "the particle shader port did not take material kind 3 (Effects' and Water's ports must register first)");
	}
}
