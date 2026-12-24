#include "SceneRenderer/Shading/MembershipPass.h"

#include "SceneRenderer/Extensions/MaterialPorts.h"
#include "SceneRenderer/Extensions/ObjectContributors.h"
#include "SceneRenderer/Extensions/RootStates.h"
#include "SceneRenderer/Shading/FrameGlobals.h"
#include "SceneRenderer/Shading/LightingDescriptors.h"
#include "Utils/Hash.h"

namespace SceneRenderer
{
	namespace
	{
		/**
		 * @brief A material port member's main pass as its property's GetRenderPasses would register it.
		 * Not cached, because the derivation witnesses miss the alpha property and texture paths, and it is cheap.
		 */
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
			a_out.passEnum = descriptors.derivedPass + Extensions::PortRules(a_port.port).passEnumBase;
			// GetRenderPasses' hint: 0 opaque, 2 or 3 decal by whether its alpha blends, 1 blended.
			a_out.hint = descriptors.opaqueInDecalGroup ? 0u : descriptors.decalGroup ? descriptors.decalGroup + 1 :
			                                                                            1u;
			a_out.lodRow = SceneCapture::LodRowOf(a_leaf, &a_port);
			return true;
		}

		/** @brief The main pass GetRenderPasses would register. a_settled asks for the pass once a fade has settled. False for cases not modelled. */
		bool LightingPass(const SceneCapture::LeafView& a_leaf, std::uint32_t a_derivedPass, bool a_settled, AccumulatedPass& a_out,
			const SceneCapture::PropertyRecord* a_layer = nullptr)
		{
			if (a_derivedPass == kNotDerived)
				return false;
			const auto* lighting = SceneCapture::LeafView::Lighting(a_layer ? a_layer : a_leaf.property);
			if (!lighting)
				return false;
			const std::uint64_t flags = lighting->flags;
			const bool blended = a_leaf.AlphaBlending();
			// Settled state, not the current fade. GetRenderPasses (1414adfb0) draws a screen-door fade of an opaque material as the plain
			// opaque pass. A blended fade (hint 9) is handled below.
			const bool translucent = lighting->materialAlpha < 1.0f || blended;
			// The ShadowDir and DefShadow bits (13, 14), for the settled state, because a member's fade is the GPU's. BuildDraws drops them on a
			// cascade miss. A layer takes none, since registrations write light masks on the main property alone (FUN_1414b2140).
			std::uint32_t sun = a_layer ? 0u : StaticShadowBits(a_leaf, true);
			std::uint32_t hint = 0;
			if (a_layer) {
				// Every pass of a layer is hint 12 (FUN_1414b2330). A translucent one is not modelled.
				if (translucent)
					return false;
				hint = kLayerHint;
			} else if (flags & 0x8004ull) {
				// Refraction is one Utility RENDER_NORMAL pass, hint 4, whatever the alpha.
				if (!Extensions::ObjectClassOn(Api::ObjectClass::Refraction) ||
					!Extensions::ObjectClassOn(Api::ObjectClass::Forward))
					return false;
				hint = 4;
			} else if (flags & 0xc000000ull)
				hint = translucent ? 3 : 2;  // the decal groups
			else if (!a_settled && BlendFading(a_leaf, lighting) && Extensions::ObjectClassOn(Api::ObjectClass::Forward)) {
				// The engine's fading pass (hint 9), drawn by the forward epoch while the fade lasts. Translucent, so no shadow bits.
				hint = kFadingHint;
				sun = 0;
			} else if (translucent && !Extensions::ObjectClassOn(Api::ObjectClass::Forward))
				return false;
			else if (translucent)
				hint = 1;  // the blended group, drawn by the forward epoch
			else if (flags & 0x8000000600000000ull)
				hint = (~static_cast<std::uint32_t>(flags >> 33) & 1u) | 6u;
			else if (flags & (1ull << 61))
				hint = 11;  // TreeAnim
			else if (!(sun & 0x2000u))
				hint = 15;  // opaque with no sun shadow work
			a_out = {};
			a_out.subPass = SubPassOf(a_leaf.AlphaTesting(), flags);
			a_out.technique = DrawnPassDescriptor((a_derivedPass & ~kShadowBits) | sun, a_out.subPass);
			a_out.passEnum = a_out.technique + 0x4800002Du;
			a_out.hint = hint;
			a_out.lodRow = SceneCapture::LodRowOf(a_leaf, lighting);
			a_out.sunTest = (sun & 0x2000u) != 0;
			return true;
		}

		MembershipPass Make(const SceneCapture::LeafView& a_leaf, const MembershipDerived& a_cached, bool a_settled)
		{
			MembershipPass answer;
			answer.derived = a_cached;
			const auto* lighting = SceneCapture::LeafView::Lighting(a_leaf.property);
			if (const auto* port = lighting ? nullptr : SceneCapture::LeafView::Port(a_leaf.property); port && Extensions::PortOn(port->port)) {
				std::uint32_t derived = kNotDerived;
				answer.ok = PortPass(a_leaf, *port, answer.pass, &derived);
				answer.derived = { port->key, port->material, port->flags, 0, false, derived };
				if (answer.ok)
					answer.pass.resident = true;
				return answer;
			}
			if (!lighting)
				return answer;
			const std::uint8_t fadeState = FadeStateOf(lighting);
			if (a_cached.property != lighting->key || a_cached.material != lighting->material || a_cached.flags != lighting->flags || a_cached.fadeState != fadeState ||
				a_cached.vertexColors != a_leaf.VertexColors()) {
				LightingDescriptors descriptors;
				const auto reason = DeriveLightingDescriptors(*lighting, a_leaf, nullptr, descriptors);
				answer.derived = { lighting->key, lighting->material, lighting->flags, fadeState, a_leaf.VertexColors(), reason == Ineligible::None ? descriptors.derivedPass : kNotDerived };
			}
			answer.ok = LightingPass(a_leaf, answer.derived.derivedPass, a_settled, answer.pass);
			if (answer.ok)
				answer.pass.resident = true;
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
		const std::uint8_t fadeState = FadeStateOf(layer);
		if (a_cached.property != layer->key || a_cached.material != layer->material || a_cached.flags != layer->flags || a_cached.fadeState != fadeState ||
				a_cached.vertexColors != a_leaf.VertexColors()) {
			LightingDescriptors descriptors;
			const auto reason = DeriveLightingDescriptors(*layer, a_leaf, nullptr, descriptors, true);
			answer.derived = { layer->key, layer->material, layer->flags, fadeState, a_leaf.VertexColors(), reason == Ineligible::None ? descriptors.derivedPass : kNotDerived };
		}
		answer.ok = LightingPass(a_leaf, answer.derived.derivedPass, false, answer.pass, layer);
		if (answer.ok)
			answer.pass.resident = true;
		return answer;
	}

	std::uint32_t MembershipWitness(const FrameGlobals& a_g)
	{
		std::uint32_t witness = Util::Fnv1a32::kOffset;
		const auto mix = [&](std::uint32_t a_value) { witness = (witness ^ a_value) * Util::Fnv1a32::kPrime; };
		mix(a_g.noSunShadowDir | (a_g.accumulator && a_g.accumulatorDeferredShadow ? 2u : 0u) | (a_g.screenDoorFades ? 4u : 0u));
		// The root test's globals, such as the fade distances.
		Extensions::RootStatesGlobalsKey(a_g, witness);
		return witness;
	}
}
