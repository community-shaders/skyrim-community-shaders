#include "SceneRenderer/Extensions/ObjectContributors.h"
#include "SceneRenderer/Extensions/Registry.h"
#include "Utils/FormReload.h"

namespace SceneRenderer::Extensions
{
	void CaptureFrameGlobals(std::array<float, kFrameGlobalsFloats>& a_out)
	{
		for (const auto& contribution : RegisteredFrameGlobals())
			contribution.capture(a_out.data() + contribution.first);
	}

	std::uint32_t ReferenceFactsOf(const RE::TESObjectREFR* a_reference)
	{
		const auto& rules = RegisteredLightingJoinRules();
		if (!a_reference || Util::FormReload::HoldsFreedForms(*a_reference))
			return rules.factsNone;
		std::uint32_t facts = 0;
		for (std::uint32_t f = 0; f < rules.factCount; ++f) {
			const auto& fact = rules.facts[f];
			const std::uint32_t value = fact.value ? fact.value(*a_reference) & ((1u << fact.width) - 1u) : (fact.sample(*a_reference) ? 1u : 0u);
			facts |= value << fact.first;
		}
		return facts;
	}

	std::uint16_t CapturePropertyBits(const RE::BSShaderProperty& a_property, const RE::BSShaderMaterial* a_material, bool a_port)
	{
		const auto& rules = RegisteredLightingJoinRules();
		std::uint16_t bits = 0;
		for (std::uint32_t i = 0; i < rules.propertyBitsCount; ++i)
			if (!a_port || rules.propertyBits[i].ports)
				bits = static_cast<std::uint16_t>(bits | (rules.propertyBits[i].capture(a_property, a_material) & rules.propertyBits[i].bits));
		return bits;
	}

	SunCasterRules& SunCasters()
	{
		static SunCasterRules rules;
		return rules;
	}

	std::uint32_t FeatureObjectBitsOf(const Api::LightingJoinView& a_view, bool a_port)
	{
		const auto& rules = RegisteredLightingJoinRules();
		std::uint32_t bits = 0;
		for (std::uint32_t i = 0; i < rules.featureBitCount; ++i)
			bits |= (!a_port || rules.featureBits[i].ports) && rules.featureBits[i].applies(a_view) ? rules.featureBits[i].bit : 0u;
		return bits;
	}

	EmissiveScale CurrentEmissiveScale(bool a_interior)
	{
		const auto& rules = RegisteredLightingJoinRules();
		return rules.emissiveScale ? EmissiveScale{ rules.emissiveScaleBit, rules.emissiveScale(a_interior) } : EmissiveScale{};
	}
}
