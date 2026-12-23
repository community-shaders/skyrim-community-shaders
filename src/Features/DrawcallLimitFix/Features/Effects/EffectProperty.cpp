// The Effect port's property capture and shading row. Pure except for engine reads, made where Core holds the property.

#include "Features/DrawcallLimitFix/Features/Effects/Effects.h"
#include "SceneRenderer/Extensions/MaterialPorts.h"
#include "SceneRenderer/Shading/LightingConstants.h"
#include "Features/DrawcallLimitFix/Features/Effects/EffectConstants.h"
#include "Features/DrawcallLimitFix/Features/Effects/EffectDescriptors.h"
#include "Features/DrawcallLimitFix/Integrations/LinearLighting/LinearLighting.h"
#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "Features/LightLimitFix.h"

#include <algorithm>

namespace DCLF::Features::Effects
{
	namespace
	{
		/** @brief The particle light config of a_material's source texture, or null. The caller holds the material. */
		const ::LightLimitFix::ParticleLightConfig* LightConfigOf(const RE::BSEffectShaderMaterial& a_material)
		{
			return globals::features::lightLimitFix.FindParticleLightConfig(a_material.sourceTexturePath.data());
		}
	}

	void CaptureEffectProperty(const Api::MaterialPortCapture& a_capture)
	{
		// Read here while the property holds the material. GetRenderPasses tests a texture path by its string pointer, not the texture.
		a_capture.emissive = static_cast<const RE::BSEffectShaderProperty&>(a_capture.property).emittanceColor;
		if (const auto* material = a_capture.property.material) {
			const auto* bytes = reinterpret_cast<const std::byte*>(material);
			const auto pathAt = [&](std::size_t a_offset) { return *reinterpret_cast<const char* const*>(bytes + a_offset) != nullptr; };
			a_capture.feature = (pathAt(0x70) ? kEffectHasSourcePath : 0u) | (pathAt(0x78) ? kEffectHasGreyscalePath : 0u);
			// An effect the engine lights itself gives none.
			if (!a_capture.property.lightData)
				if (const auto* config = LightConfigOf(*static_cast<const RE::BSEffectShaderMaterial*>(material)))  // lifetime-ok: the property holds it
					a_capture.feature |= kEffectParticleLight | (config->cull ? kEffectParticleLightCull : 0u);
		}
	}

	const void* EffectEmissive(const RE::BSShaderProperty& a_property)
	{
		// FUN_141480fc0 re-points emittanceColor as it does a Lighting property's emissiveColor.
		return static_cast<const RE::BSEffectShaderProperty&>(a_property).emittanceColor;
	}

	bool EffectLights(const RE::BSShaderProperty& a_property)
	{
		using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
		constexpr std::uint64_t kSprite = static_cast<std::uint64_t>(Flag::kSoftEffect) | static_cast<std::uint64_t>(Flag::kZBufferTest);
		const auto* material = static_cast<const RE::BSEffectShaderMaterial*>(a_property.material);  // lifetime-ok: the property holds it
		return material && (static_cast<std::uint64_t>(a_property.flags.underlying()) & kSprite) == kSprite && LightConfigOf(*material);
	}

	void EffectLightColour(const RE::BSShaderProperty& a_property, float (&a_colour)[4])
	{
		if (!EffectLights(a_property))
			return;
		const auto& material = *static_cast<const RE::BSEffectShaderMaterial*>(a_property.material);  // lifetime-ok: the property holds it
		a_colour[0] = material.baseColor.red;
		a_colour[1] = material.baseColor.green;
		a_colour[2] = material.baseColor.blue;
		a_colour[3] = material.baseColorScale;
	}

	void SampleEffectShading(Api::MaterialPortShading& a_shading)
	{
		// As SetupGeometry (0x1414eab10) writes PropertyColor. Alpha is the material's base alpha times the fade node's currentFade.
		// Free: the inputs are the property's record, taken in its write hooks; otherwise they are read here.
		const auto inputs = a_shading.inputs ? *a_shading.inputs : ReadShadingInputs(a_shading.property);
		auto& row = a_shading.out;
		auto& shading = row.shading;
		shading.materialData[0] = shading.materialData[1] = 0.0f;
		shading.materialData[2] = a_shading.member && inputs.hasMaterial ? inputs.materialAlpha : inputs.alpha;
		// 1 picks the cloud light, as FUN_1414fcf80 does for a kCloudLOD property. 0 picks the sun.
		const bool cloudLight = (inputs.flags & static_cast<std::uint64_t>(RE::BSShaderProperty::EShaderPropertyFlag::kCloudLOD)) != 0;
		shading.materialData[3] = cloudLight ? 1.0f : 0.0f;
		shading.emitColor[0] = inputs.hasEmissive ? inputs.emissive[0] : 1.0f;
		shading.emitColor[1] = inputs.hasEmissive ? inputs.emissive[1] : 1.0f;
		shading.emitColor[2] = inputs.hasEmissive ? inputs.emissive[2] : 1.0f;
		// Linear Lighting's EffectGeometryUpload converts it unless the pass maps greyscale to colour. The port draws no membrane.
		if (const auto* space = Integrations::LinearLighting::LiveWorkingSpace(); space && !(a_shading.pass & EffectFlag::GrayscaleToColor))
			Integrations::LinearLighting::ToWorking(*space, shading.emitColor);
		shading.ssrSpecular = 0.0f;
		row.written = 4u | 0x70u;  // MaterialData.w is DCLF-only, with no engine write to compare
		row.padding = 0u;
		std::fill(std::begin(row.featureBlock), std::end(row.featureBlock), 0.0f);
	}
}
