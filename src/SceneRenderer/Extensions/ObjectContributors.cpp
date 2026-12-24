// The shading and frame-globals contributions' calls.

#include "SceneRenderer/Extensions/ObjectContributors.h"
#include "SceneRenderer/Extensions/Registry.h"

namespace SceneRenderer::Extensions
{
	void DeriveShading(const RE::BSShaderProperty& a_property, std::uint64_t a_flags, const RE::BSFadeNode* a_fadeNode,
		std::span<float, Api::kShadingBlockWords> a_block)
	{
		for (const auto& contribution : RegisteredShadingContributions())
			if (a_flags & contribution.propertyFlags)
				contribution.derive({ a_property, a_fadeNode, a_block });
	}

	bool DerivesShading(std::uint64_t a_flags)
	{
		for (const auto& contribution : RegisteredShadingContributions())
			if (a_flags & contribution.propertyFlags)
				return true;
		return false;
	}

	const ShadingBlock& ShadingBlockRule()
	{
		static const ShadingBlock rule = [] {
			ShadingBlock block;
			for (const auto& contribution : RegisteredShadingContributions())
				if (contribution.blockWords) {
					block.objectFlags = contribution.objectFlags;
					block.blockWords = contribution.blockWords;
					block.variables = contribution.vsVariables;
					for (const auto& variable : contribution.vsVariables)
						block.vsMask |= 1ull << variable.variable;
				}
			return block;
		}();
		return rule;
	}

	void CaptureFrameGlobals(std::array<float, kFrameGlobalsFloats>& a_out)
	{
		for (const auto& contribution : RegisteredFrameGlobals())
			contribution.capture(a_out.data() + contribution.first);
	}

	std::uint32_t ReferenceFactsOf(const RE::TESObjectREFR* a_reference)
	{
		const auto& rules = RegisteredLightingJoinRules();
		if (!a_reference)
			return rules.factsNone;
		std::uint32_t facts = 0;
		for (std::uint32_t f = 0; f < rules.factCount; ++f) {
			const auto& fact = rules.facts[f];
			const std::uint32_t value = fact.value ? fact.value(*a_reference) & ((1u << fact.width) - 1u) : (fact.sample(*a_reference) ? 1u : 0u);
			facts |= value << fact.first;
		}
		return facts;
	}

	std::uint16_t CapturePropertyBits(const RE::BSShaderProperty& a_property, bool a_port)
	{
		const auto& rules = RegisteredLightingJoinRules();
		std::uint16_t bits = 0;
		for (std::uint32_t i = 0; i < rules.propertyBitsCount; ++i)
			if (!a_port || rules.propertyBits[i].ports)
				bits = static_cast<std::uint16_t>(bits | (rules.propertyBits[i].capture(a_property) & rules.propertyBits[i].bits));
		return bits;
	}

	std::uint32_t LightingObjectFlagsOf(const Api::LightingJoinView& a_view)
	{
		const auto& rules = RegisteredLightingJoinRules();
		std::uint32_t flags = 0;
		for (std::uint32_t i = 0; i < rules.objectFlagCount; ++i)
			flags |= rules.objectFlags[i].applies(a_view) ? rules.objectFlags[i].objectFlag : 0u;
		return flags;
	}

	namespace
	{
		std::uint32_t frameSunCasterExclusions = 0;  // render thread
		bool sunWindowClip = false;  // render thread
		bool sunWindowMapsPending = false;  // render thread
		std::vector<std::pair<std::uint32_t, CasterClipTexture>> frameCasterClipTextures;  // render thread, by slot
		std::vector<std::string_view> sunCasterClipIds;  // written at install
		CasterCulling (*casterCullingRule)() = nullptr;  // written at install
	}

	void ExcludeSunCasters(std::uint32_t a_bits) { frameSunCasterExclusions |= a_bits & SunCasterExclusionBits(); }
	std::uint32_t FrameSunCasterExclusions() { return frameSunCasterExclusions; }
	void ResetFrameSunCasterExclusions()
	{
		frameSunCasterExclusions = 0;
		frameCasterClipTextures.clear();
	}
	void SetSunWindowClip(bool a_on) { sunWindowClip = a_on; }
	bool SunWindowClip() { return sunWindowClip; }
	void SetCasterCullingRule(CasterCulling (*a_rule)()) { casterCullingRule = a_rule; }
	bool HasCasterCullingRule() { return casterCullingRule != nullptr; }
	CasterCulling FrameCasterCulling() { return casterCullingRule ? casterCullingRule() : CasterCulling{}; }
	void SetSunWindowMapsPending(bool a_pending) { sunWindowMapsPending = a_pending; }
	bool SunWindowMapsPending() { return sunWindowMapsPending; }
	void SetSunCasterClipTexture(std::uint32_t a_slot, CasterClipTexture a_texture) { frameCasterClipTextures.emplace_back(a_slot, a_texture); }
	CasterClipTexture SunCasterClipTexture(std::uint32_t a_slot)
	{
		for (const auto& [slot, texture] : frameCasterClipTextures)
			if (slot == a_slot)
				return texture;
		return {};
	}
	void SetSunCasterClipIds(std::span<const std::string_view> a_ids) { sunCasterClipIds.assign(a_ids.begin(), a_ids.end()); }
	std::span<const std::string_view> SunCasterClipIds() { return sunCasterClipIds; }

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

	std::uint32_t LightingKeyBitsOf(const Api::LightingJoinView& a_view)
	{
		const auto& rules = RegisteredLightingJoinRules();
		for (std::uint32_t i = 0; i < rules.keyBitsCount; ++i)
			if (const auto bits = rules.keyBits[i].keyBits(a_view) & ((1u << kLightingKeySpareBits) - 1))
				return bits;
		return 0;
	}

	std::uint32_t LightingKeyPermutation(std::uint32_t a_keyBits)
	{
		const auto& rules = RegisteredLightingJoinRules();
		std::uint32_t permutation = 0;
		for (std::uint32_t i = 0; i < rules.keyBitsCount; ++i)
			permutation |= rules.keyBits[i].permutation(a_keyBits);
		return permutation;
	}

	std::uint32_t DeriveLightingPass(std::uint32_t a_pass, const Api::LightingJoinView& a_view)
	{
		const auto& rules = RegisteredLightingJoinRules();
		for (std::uint32_t i = 0; i < rules.deriveCount; ++i)
			a_pass = rules.derives[i](a_pass, a_view);
		return a_pass;
	}
}
