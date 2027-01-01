#include "SceneRenderer/Shading/MembershipPass.h"

#include "SceneRenderer/Extensions/MaterialPorts.h"
#include "SceneRenderer/Extensions/ObjectContributors.h"
#include "SceneRenderer/Extensions/RootStates.h"
#include "SceneRenderer/Shading/FrameGlobals.h"
#include "Utils/Hash.h"

namespace SceneRenderer
{
	namespace
	{
		/** @brief As the property's GetRenderPasses would register it. Not cached: the witnesses miss the alpha property and texture paths. */
		bool PortPass(const SceneCapture::LeafView& a_leaf, const SceneCapture::PropertyRecord& a_port, AccumulatedPass& a_out, std::uint32_t* a_derived)
		{
			LightingDescriptors descriptors;
			const bool derived = Extensions::DerivePort(a_port.port, a_port, a_leaf, descriptors) == Ineligible::None;
			if (a_derived)
				*a_derived = derived ? descriptors.derivedPass : kNotDerived;
			if (!derived)
				return false;
			a_out = {};
			a_out.subPass = SubPassOf(a_leaf.AlphaTesting(), a_port.flags);
			a_out.technique = descriptors.derivedPass;
			return true;
		}

		/** @brief a_settled asks for the pass once a fade has settled. False for cases not modelled. */
		bool LightingPass(const SceneCapture::LeafView& a_leaf, std::uint32_t a_derivedPass, bool a_settled, AccumulatedPass& a_out,
			const SceneCapture::PropertyRecord* a_layer = nullptr)
		{
			if (a_derivedPass == kNotDerived)
				return false;
			const auto* lighting = SceneCapture::LeafView::Lighting(a_layer ? a_layer : a_leaf.property);
			if (!lighting)
				return false;
			const std::uint64_t flags = lighting->flags;
			// The ShadowDir and DefShadow bits (13, 14) as settled: a member's fade is the GPU's, and BuildDraws drops them on a cascade miss.
			// Registrations write light masks on the main property alone (AE 106567), so a layer takes none.
			std::uint32_t sun = a_layer ? 0u : StaticShadowBits(a_leaf, true);
			bool fading = false, blendFade = false;
			// A layer's draw (AE 106570) applies no alpha property, and a refracting object's Utility RENDER_NORMAL pass is the same whatever the alpha.
			if (!a_settled && !a_layer && !(flags & 0x8004ull)) {
				if (flags & 0xc000000ull) {
					// A fading node's opaque decals are blended while the fade lasts.
					fading = DecalFading(a_leaf, lighting);
				} else if (BlendFading(a_leaf, lighting)) {
					// Drawn by the forward epoch. Translucent, so no shadow bits.
					fading = blendFade = true;
					sun = 0;
				}
			}
			// GetRenderPasses does not know that the sun lights the interior.
			const std::uint32_t sunlit = SunlitInteriorBits();
			a_out = {};
			a_out.subPass = SubPassOf(a_leaf.AlphaTesting(), flags);
			a_out.technique = DrawnPassDescriptor((a_derivedPass & ~kShadowBits) | sun | sunlit, a_out.subPass);
			a_out.fading = fading;
			a_out.blendFade = blendFade;
			// In a sunlit interior the shadow mask is dark beyond the cascades, so a pass that meets none of them keeps the bit.
			a_out.sunTest = !sunlit && (sun & kShadowDirBit) != 0;
			return true;
		}

		MembershipPass Make(const SceneCapture::LeafView& a_leaf, const MembershipDerived& a_cached, bool a_settled)
		{
			MembershipPass answer;
			answer.derived = a_cached;
			const auto* lighting = SceneCapture::LeafView::Lighting(a_leaf.property);
			if (const auto* port = lighting ? nullptr : SceneCapture::LeafView::Port(a_leaf.property); port) {
				std::uint32_t derived = kNotDerived;
				answer.ok = PortPass(a_leaf, *port, answer.pass, &derived);
				answer.derived = { port->key, port->material, port->flags, false, derived };
				return answer;
			}
			if (!lighting)
				return answer;
			if (a_cached.property != lighting->key || a_cached.material != lighting->material || a_cached.flags != lighting->flags ||
				a_cached.vertexColors != a_leaf.VertexColors()) {
				LightingDescriptors descriptors;
				const auto reason = DeriveLightingDescriptors(*lighting, a_leaf, nullptr, descriptors);
				answer.derived = { lighting->key, lighting->material, lighting->flags, a_leaf.VertexColors(), reason == Ineligible::None ? descriptors.derivedPass : kNotDerived };
			}
			answer.ok = LightingPass(a_leaf, answer.derived.derivedPass, a_settled, answer.pass);
			return answer;
		}
	}

	MembershipPass MakeMembershipPass(const SceneCapture::LeafView& a_leaf, const MembershipDerived& a_cached)
	{
		return Make(a_leaf, a_cached, false);
	}

	MembershipPass MakeSettledMembershipPass(const SceneCapture::LeafView& a_leaf, const MembershipDerived& a_cached)
	{
		return Make(a_leaf, a_cached, true);
	}

	MembershipPass MakeMembershipLayerPass(const SceneCapture::LeafView& a_leaf, const MembershipDerived& a_cached)
	{
		MembershipPass answer;
		answer.derived = a_cached;
		const auto* layer = SceneCapture::LeafView::Lighting(a_leaf.layer);
		if (!layer)
			return answer;
		if (a_cached.property != layer->key || a_cached.material != layer->material || a_cached.flags != layer->flags ||
			a_cached.vertexColors != a_leaf.VertexColors()) {
			LightingDescriptors descriptors;
			const auto reason = DeriveLightingDescriptors(*layer, a_leaf, nullptr, descriptors, true);
			answer.derived = { layer->key, layer->material, layer->flags, a_leaf.VertexColors(), reason == Ineligible::None ? descriptors.derivedPass : kNotDerived };
		}
		answer.ok = LightingPass(a_leaf, answer.derived.derivedPass, false, answer.pass, layer);
		return answer;
	}

	std::uint32_t MembershipWitness(const FrameGlobals& a_g)
	{
		std::uint32_t witness = Util::Fnv1a32::kOffset;
		const auto mix = [&](std::uint32_t a_value) { witness = (witness ^ a_value) * Util::Fnv1a32::kPrime; };
		mix(a_g.noSunShadowDir | (a_g.accumulator && a_g.accumulatorDeferredShadow ? 2u : 0u) | (a_g.screenDoorFades ? 4u : 0u) | (a_g.sunlitInterior ? 8u : 0u));
		Api::MixRootGlobals(a_g, witness);
		return witness;
	}
}
