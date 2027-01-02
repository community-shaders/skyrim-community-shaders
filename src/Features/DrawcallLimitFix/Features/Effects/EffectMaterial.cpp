// BSEffectShader::SetupMaterial (AE 107525) without the membrane half.

#include "Features/DrawcallLimitFix/Features/Effects/EffectConstants.h"
#include "Features/DrawcallLimitFix/Features/Effects/EffectDescriptors.h"
#include "Features/DrawcallLimitFix/Features/Effects/Effects.h"
#include "Features/DrawcallLimitFix/Integrations/LinearLighting/LinearLighting.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Extensions/MaterialPorts.h"
#include "SceneRenderer/Shading/MaterialPortFrame.h"

#include <bit>
#include <cstring>

namespace DCLF::Features::Effects
{
	namespace
	{
		constexpr std::uint32_t kEffectMaterialBytes = 0x88;
		// BSEffectShaderMaterial's.
		constexpr std::uint16_t kFalloff = 0x38;  // start angle, stop angle, start opacity, stop opacity
		constexpr std::uint16_t kBaseColor = 0x48;
		constexpr std::uint16_t kSourceTexture = 0x58;
		constexpr std::uint16_t kGreyscaleTexture = 0x60;
		constexpr std::uint16_t kSoftFalloffDepth = 0x68;
		constexpr std::uint16_t kBaseColorScale = 0x6c;
		constexpr std::uint16_t kClampMode = 0x80;
		constexpr std::uint16_t kLightingInfluence = 0x81;
		// Double-buffered, 8 bytes apart, as in Lighting.
		constexpr std::uint16_t kTexcoordOffset = 0x0c;
		constexpr std::uint16_t kTexcoordScale = 0x1c;
		// 1/255 with the engine's exact bits (AE 188104).
		constexpr std::uint32_t kInverse255Bits = 0x3b808081u;
		constexpr std::uint32_t kFilterBilinear = 1;
		constexpr std::uint32_t kFilterAnisotropic = 3;
		constexpr std::uint16_t kEffectTextureFields[] = { kSourceTexture, kGreyscaleTexture };

		// Effect controllers change them every frame, so the frame owns these variables rather than the record. No other record value reads those bytes.
		constexpr std::uint16_t kNoScale = Api::MaterialFrameComponent::kNoScale;
		enum : std::size_t
		{
			kFrameFalloff,
			kFrameBaseColor,
			kFrameBaseColorScale
		};
		constexpr Api::MaterialFrameVariable kEffectFrameVariables[] = {
			{ .pixel = false, .variable = kEffectVSFalloffData, .first = kFalloff, .end = kFalloff + 16, .components = { { { kFalloff, kNoScale }, { kFalloff + 4, kNoScale }, { kFalloff + 8, kNoScale }, { kFalloff + 12, kNoScale } } } },
			{ .pixel = true, .variable = kEffectPSBaseColor, .first = kBaseColor, .end = kBaseColor + 16, .components = { { { kBaseColor, kBaseColorScale }, { kBaseColor + 4, kBaseColorScale }, { kBaseColor + 8, kBaseColorScale }, { kBaseColor + 12, kNoScale } } }, .alternateBits = EffectFlag::GrayscaleToColor, .alternate = { { { kBaseColor, kNoScale }, { kBaseColor + 4, kNoScale }, { kBaseColor + 8, kNoScale }, { kBaseColor + 12, kNoScale } } }, .workingColour = true, .workingColourExceptBits = EffectFlag::GrayscaleToColor | EffectFlag::Blood },
			// The shader reads x alone, and only for a palette colour, where BaseColor leaves the scale out.
			{ .pixel = true, .variable = kEffectPSBaseColorScale, .first = kBaseColorScale, .end = kBaseColorScale + 4, .components = { { { kBaseColorScale, kNoScale }, { kBaseColorScale, kNoScale }, { kBaseColorScale, kNoScale }, { kBaseColorScale, kNoScale } } } },
		};

		const StageLayout& EffectVSLayout()
		{
			static const StageLayout layout = MakeStageLayout(kEffectVSVariables, kEffectVSSized, kEffectVSScratch);
			return layout;
		}

		const StageLayout& EffectPSLayout()
		{
			static const StageLayout layout = MakeStageLayout(kEffectPSVariables, {}, {});
			return layout;
		}

		// False for membrane passes and for greyscale passes without a palette.
		bool EvaluateEffect(Api::MaterialPortEvaluation& a_port)
		{
			const std::uint32_t pass = a_port.passDescriptor;
			if (a_port.Port() != kMaterialKindEffect || a_port.Size() < kEffectMaterialBytes || !a_port.FrameSampled())
				return false;
			if (pass & EffectFlag::Membrane)
				return false;
			a_port.ResetRecord(kMaterialKindEffect);

			const auto& vs = EffectVSLayout();
			const auto& ps = EffectPSLayout();
			float* const vsFloats = a_port.VSFloats();
			float* const psFloats = a_port.PSFloats();
			const auto bits = [&](std::size_t a_offset) { return a_port.At<std::uint32_t>(a_offset); };
			const auto setPS = [&](std::uint32_t a_variable, std::uint32_t a_component, float a_value) {
				psFloats[ps.offset[a_variable] + a_component] = a_value;
			};
			const auto copyVS = [&](std::uint32_t a_variable, std::uint32_t a_component, std::size_t a_offset) {
				const std::uint32_t value = bits(a_offset);
				std::memcpy(&vsFloats[vs.offset[a_variable] + a_component], &value, sizeof(value));
			};
			const auto copyPS = [&](std::uint32_t a_variable, std::uint32_t a_component, std::size_t a_offset) {
				const std::uint32_t value = bits(a_offset);
				std::memcpy(&psFloats[ps.offset[a_variable] + a_component], &value, sizeof(value));
			};

			if (pass & EffectFlag::Texture) {
				a_port.SetFilterMode(0, kFilterAnisotropic);
				if (a_port.HasTexture(kSourceTexture))
					a_port.BindTexture(0, a_port.View(kSourceTexture), a_port.At<std::uint8_t>(kClampMode));
				const std::size_t buffer = std::size_t(a_port.TextureTransformBuffer() & 1u) * 8;
				copyVS(kEffectVSTexcoordOffset, 0, kTexcoordOffset + buffer);
				copyVS(kEffectVSTexcoordOffset, 1, kTexcoordOffset + 4 + buffer);
				copyVS(kEffectVSTexcoordOffset, 2, kTexcoordScale + buffer);
				copyVS(kEffectVSTexcoordOffset, 3, kTexcoordScale + 4 + buffer);
			}
			if (pass & (EffectFlag::GrayscaleToColor | EffectFlag::GrayscaleToAlpha)) {
				// The engine dereferences the palette without a null check.
				if (!a_port.HasTexture(kGreyscaleTexture))
					return false;
				a_port.BindTexture(4, a_port.View(kGreyscaleTexture), 0);
				a_port.SetFilterMode(4, kFilterBilinear);
			}

			// The first value of a frame variable. The frame's rows have the later ones.
			const auto* space = Integrations::LinearLighting::FrameWorkingSpace(a_port.frame.contributors);
			const auto setFrame = [&](std::size_t a_index) {
				const auto& variable = kEffectFrameVariables[a_index];
				const auto value = variable.Value(
					pass, [&](std::uint16_t a_offset) { return a_port.At<float>(a_offset); },
					[&](float* a_rgb) {
						if (space)
							Integrations::LinearLighting::ToWorking(*space, a_rgb);
					});
				float* const to = variable.pixel ? psFloats + ps.offset[variable.variable] : vsFloats + vs.offset[variable.variable];
				std::memcpy(to, value.data(), variable.end - variable.first);
			};
			setFrame(kFrameBaseColor);
			// The palette needs the scale apart.
			if (pass & EffectFlag::GrayscaleToColor)
				setFrame(kFrameBaseColorScale);
			setPS(kEffectPSLightingInfluence, 0, static_cast<float>(a_port.At<std::uint8_t>(kLightingInfluence)) * std::bit_cast<float>(kInverse255Bits));
			if (pass & EffectFlag::Soft) {
				// The engine writes near * far / softFalloffDepth. The shader divides here, so the record does not change with the camera.
				copyPS(kEffectPSLightingInfluence, 1, kSoftFalloffDepth);
				copyVS(kEffectVSSoftMaterialParams, 0, kSoftFalloffDepth);
			}
			if (pass & EffectFlag::Falloff)
				setFrame(kFrameFalloff);
			return true;
		}

		void DeriveEffect(Api::MaterialPortDerivation& a_derivation)
		{
			a_derivation.reason = DeriveEffectDescriptors(a_derivation.property, a_derivation.leaf, *a_derivation.out);
		}
	}

	void RegisterPort(Api::InstallContext& a_context)
	{
		static const Api::MaterialPortContribution port{
			.kind = kMaterialKindEffect,
			.name = "effect",
			.shaderType = static_cast<std::uint8_t>(RE::BSShader::Type::Effect),
			.propertyRtti = []() -> const void* { return REL::Relocation<const RE::NiRTTI*>{ RE::BSEffectShaderProperty::Ni_RTTI }.get(); },
			.materialVtable = []() -> const void* { return reinterpret_cast<const void*>(RE::VTABLE_BSEffectShaderMaterial[0].address()); },
			.materialBytes = kEffectMaterialBytes,
			.textureFields = kEffectTextureFields,
			.vs = { .variables = kEffectVSVariables, .sized = kEffectVSSized, .scratch = kEffectVSScratch, .groups = { kEffectVSGroups[0], kEffectVSGroups[1], kEffectVSGroups[2] }, .first = { kEffectVSFirstVariable[0], kEffectVSFirstVariable[1], kEffectVSFirstVariable[2] }, .names = kEffectVSNames, .places = kEffectVSPlaces },
			.ps = { .variables = kEffectPSVariables, .groups = { kEffectPSGroups[0], kEffectPSGroups[1], kEffectPSGroups[2] }, .first = { kEffectPSFirstVariable[0], kEffectPSFirstVariable[1], kEffectPSFirstVariable[2] }, .names = kEffectPSNames, .places = kEffectPSPlaces },
			.rules = { .passEnumBase = kEffectPassEnumBase, .deferredPixelBit = EffectFlag::Deferred, .projectedPassBit = EffectFlag::ProjectedUv, .projectedNoiseSlot = kEffectProjectedNoiseSlot, .frameVSVariable = kEffectVSTexcoordOffset, .materialAlpha = kBaseColor + 12, .techniqueRows = false, .rawPermutation = true, .emissiveAlwaysListed = true, .particleGeometry = true },
			.frameVariables = kEffectFrameVariables,
			.capture = &CaptureEffectProperty,
			.derive = &DeriveEffect,
			.evaluate = &EvaluateEffect,
			.shading = &SampleEffectShading,
			.emissiveOf = &EffectEmissive,
			.colourOf = &EffectLightColour,
		};
		a_context.RegisterMaterialPort(port);
	}
}
