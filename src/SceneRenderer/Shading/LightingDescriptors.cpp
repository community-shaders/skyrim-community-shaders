
#include "SceneRenderer/Shading/LightingDescriptors.h"
#include "SceneRenderer/EngineAccess/Lifetime.h"

#include "SceneRenderer/EngineAccess/Capture/SceneCapture.h"
#include "SceneRenderer/EngineAccess/EngineAccess.h"
#include "SceneRenderer/Extensions/ClassifyInputs.h"
#include "SceneRenderer/Extensions/MainRanges.h"
#include "SceneRenderer/Extensions/ObjectContributors.h"
#include "SceneRenderer/Handoff/ShadowViews.h"
#include "SceneRenderer/Render/IndirectDraws.h"
#include "SceneRenderer/Shading/FrameGlobals.h"
#include "ShaderCache.h"
#include "State.h"

namespace SceneRenderer
{
	namespace
	{
		using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
		using Technique = SIE::ShaderCache::LightingShaderTechniques;
		using LightingFlag = SIE::ShaderCache::LightingShaderFlags;

		constexpr std::uint64_t Bit(Flag a_flag) { return static_cast<std::uint64_t>(a_flag); }
		constexpr std::uint32_t Bit(LightingFlag a_flag) { return static_cast<std::uint32_t>(a_flag); }

		bool ContributedTechniqueOn(std::uint32_t a_technique)
		{
			static const auto& techniques = Extensions::RegisteredTechniques();
			return Extensions::TechniqueOn(techniques, a_technique);
		}

		// Objects of other techniques are not drawn.
		bool IsSupportedTechnique(std::uint32_t a_technique)
		{
			switch (static_cast<Technique>(a_technique)) {
			case Technique::None:
			case Technique::Envmap:
			case Technique::Glowmap:
			case Technique::Parallax:
			// SetupMaterial writes their constants and textures, which the material records take from the engine's evaluation.
			case Technique::ParallaxOcc:
			case Technique::MultilayerParallax:
			// A multi-index shape's ice or snow layer. SparkleParams comes from SetupMaterial, and SetupGeometry's projected textures replace slot 10.
			case Technique::MultiIndexSparkle:
				return true;
			// Techniques the features contribute, such as actor skin, TreeAnim, MTLand and the LOD techniques.
			default:
				return ContributedTechniqueOn(a_technique);
			}
		}

		// As BSLightingShader::SetupTechnique splits the pass descriptor.
		constexpr std::uint32_t VertexDescriptorFromPass(std::uint32_t d)
		{
			return (d & 0x48007u) | ((d & 0x20a00u) ? 0x200u : 0u) | (d & 0x3f000000u);
		}

		// Bits 3-8 go except what the pass rules keep. TruePBR keeps bits 3-5, so only the shadow light count is dropped.
		std::uint32_t PixelDescriptorFromPass(std::uint32_t d)
		{
			const auto& rules = Api::LightingPassRule();
			std::uint32_t p = d & ~(Extensions::LightingPixelDropped() | rules.pixelMoveFrom);
			if (d & rules.pixelMoveFrom)
				p |= rules.pixelMoveTo;
			if ((p & 0x4u) == 0)  // Skinned is kept only with ModelSpaceNormals
				p &= ~0x2u;
			return p | 1u;  // VC is always set
		}
	}

	RE::BSShaderProperty* LayerPropertyOf(const RE::BSGeometry& a_geometry)
	{
		if (!MultiIndexGeometryType(static_cast<std::uint8_t>(const_cast<RE::BSGeometry&>(a_geometry).GetType().get())))
			return nullptr;
		// A skinned shape's layer draws the skin's partitions, not the second index list.
		const auto& data = static_cast<const RE::BSMultiIndexTriShape&>(a_geometry).GetMultiIndexTrishapeRuntimeData();
		if (!a_geometry.GetGeometryRuntimeData().skinInstance &&
			(!data.altIndexBuffer || !*reinterpret_cast<ID3D11Buffer* const*>(data.altIndexBuffer) || data.altPrimCount == 0))
			return nullptr;
		return static_cast<const RE::BSMultiIndexTriShape&>(a_geometry).GetMultiIndexTrishapeMaterialData().additionalShaderProperty.get();
	}

	std::uint32_t SunlitInteriorBits() { return FrameGlobals::Current().sunlitInterior ? kShadowDirBit : 0u; }

	std::uint32_t StaticShadowBits(const SceneCapture::LeafView& a_leaf, bool a_settled, const SceneCapture::PropertyRecord* a_property)
	{
		const auto& g = FrameGlobals::Current();
		const auto* lighting = SceneCapture::LeafView::Lighting(a_property ? a_property : a_leaf.property);
		if (!lighting || !g.accumulator)
			return 0;
		const std::uint64_t flags = lighting->flags;
		const auto* fadeNode = lighting->fadeNode ? a_leaf.FadeNodeOf(lighting) : nullptr;
		// a_settled: fully faded in whatever the node holds, because a member's fade is the GPU's.
		const float fade = fadeNode && !a_settled ? fadeNode->currentFade : 1.0f;
		const float alpha = lighting->materialAlpha * fade;  // 1 without a material
		const bool blended = a_leaf.AlphaBlending();
		// GetRenderPasses: local_164, local_167, local_165/local_168 and local_158.
		const bool translucent = alpha < 1.0f || blended;
		const bool screenDoor = g.screenDoorFades && fadeNode && fadeNode->fadeDoor && fade < 1.0f &&
		                        !(flags & (1ull << 19));
		constexpr std::uint64_t kOpaqueClasses = 0x800c000000ull;
		const bool eligible = !translucent || (screenDoor && !blended) || (flags & kOpaqueClasses);
		bool deferred = g.accumulatorDeferredShadow != 0;
		if (!screenDoor || blended)
			deferred = deferred && !((alpha < 1.0f || blended || (flags & (1ull << 33))) && !(flags & kOpaqueClasses));
		bool shadowDir = deferred && eligible && !g.noSunShadowDir;
		bool defShadow = deferred;
		if (!(flags & 0x800c000100ull) && !lighting->shadowPasses)
			shadowDir = defShadow = false;
		return (shadowDir ? 0x2000u : 0u) | (defShadow ? 0x4000u : 0u) | (defShadow && !shadowDir ? 0x40u : 0u);
	}

	bool BlendFading(const SceneCapture::LeafView& a_leaf, const SceneCapture::PropertyRecord* a_property)
	{
		const auto* lighting = SceneCapture::LeafView::Lighting(a_property);
		if (!lighting)
			return false;
		const std::uint64_t flags = lighting->flags;
		// Decals (hints 2 and 3), refraction (hint 4) and bit 19 (hint 10, the stencil dither) take other passes.
		if (flags & (0xc000000ull | 0x8004ull | (1ull << 19)))
			return false;
		const auto* fadeNode = lighting->fadeNode ? a_leaf.FadeNodeOf(lighting) : nullptr;
		if (!fadeNode || !(fadeNode->currentFade < 1.0f))
			return false;
		// A screen-door fade without blending stays opaque (AdditionalAlphaMask).
		const bool screenDoor = FrameGlobals::Current().screenDoorFades && fadeNode->fadeDoor;
		return !screenDoor || a_leaf.AlphaBlending();
	}

	bool DecalFading(const SceneCapture::LeafView& a_leaf, const SceneCapture::PropertyRecord* a_property)
	{
		const auto* lighting = SceneCapture::LeafView::Lighting(a_property);
		if (!lighting || !(lighting->flags & 0xc000000ull) || (lighting->flags & 0x8004ull) || lighting->materialAlpha < 1.0f || a_leaf.AlphaBlending())
			return false;
		const auto* fadeNode = lighting->fadeNode ? a_leaf.FadeNodeOf(lighting) : nullptr;
		return fadeNode && fadeNode->currentFade < 1.0f;
	}

	LodFadeFrame SampleLodFadeFrame()
	{
		const auto& g = FrameGlobals::Current();
		LodFadeFrame frame;
		std::ranges::copy(g.eye, frame.eye);
		frame.lodAdjust = g.lodAdjust;
		frame.specularStart = g.specularStart;
		frame.specularEnd = g.specularEnd;
		frame.envmapStart = g.envmapStart;
		frame.envmapEnd = g.envmapEnd;
		frame.metricScale = g.metricScale;
		frame.defaultScale = g.fadeDefaultScale;
		frame.metricOverride = g.fadeSpecialA;
		frame.overridden = g.fadeSpecialA != g.fadeSpecialB ? 1.0f : 0.0f;
		std::ranges::copy(g.fadeTypeDivisors, frame.divisors);
		frame.fadesOn = g.fadesOn ? 1.0f : 0.0f;
		frame.refractionStart = g.refractionStart;
		frame.refractionEnd = g.refractionEnd;
		return frame;
	}

	DecalFadeFrame SampleDecalFadeFrame()
	{
		const auto& g = FrameGlobals::Current();
		return { .start = g.decalStart, .end = g.decalEnd };
	}

	std::array<float, 4> LodFadeNodeRow(std::uint64_t a_propertyFlags, const float* a_centre, std::uint8_t a_lodTypeByte, bool a_ignoreFade,
		bool a_lighting)
	{
		// Only BSLightingShaderProperty's GetRenderPasses fades decals. A refracting one is drawn as refraction alone.
		const bool decal = a_lighting && DecalLodFades(a_propertyFlags) && !(a_propertyFlags & (Bit(Flag::kRefraction) | Bit(Flag::kTempRefraction)));
		// A shape without a fade node has the engine's default one, whose decals fade by their own bound.
		if (!a_centre)
			return { 0.0f, 0.0f, 0.0f, decal ? kLodFadeDecal + kLodFadeNodeless : -1.0f };
		// A refraction property's own fade is fade-sensitive too, unless kNoFade.
		const std::uint64_t flags = a_propertyFlags;
		const bool refractionFades = (flags & (Bit(Flag::kRefraction) | Bit(Flag::kTempRefraction))) && !(flags & Bit(Flag::kNoFade));
		const bool held = (!(flags & (Bit(Flag::kSpecular) | Bit(Flag::kMultiIndexSnow) | Bit(Flag::kEnvMap))) && !refractionFades) || a_ignoreFade;
		return { a_centre[0], a_centre[1], a_centre[2], static_cast<float>(a_lodTypeByte & 0xF) + (held ? kLodFadeHeld : 0.0f) + (decal && !a_ignoreFade ? kLodFadeDecal : 0.0f) };
	}

	std::array<float, 4> LodFadeNodeOf(const RE::NiAVObject& a_geometry, const RE::BSShaderProperty* a_property)
	{
		const auto* node = Engine::Lifetime::FadeNodeOf(a_geometry, a_property);
		const std::uint64_t flags = a_property ? a_property->flags.underlying() : 0u;
		const bool lighting = DecalLodFades(flags) && netimmerse_cast<const RE::BSLightingShaderProperty*>(a_property);
		if (!node || node == Engine::EmptyFadeNode())
			return LodFadeNodeRow(flags, nullptr, 0, false, lighting);
		const auto& center = node->worldBound.center;
		const float centre[3]{ center.x, center.y, center.z };
		return LodFadeNodeRow(flags, centre, Engine::At<std::uint8_t>(node, 0x153), node->GetFlags().any(RE::NiAVObject::Flag::kIgnoreFade), lighting);
	}

	static_assert(kLightingPixelDeferred == static_cast<std::uint32_t>(SIE::ShaderCache::LightingShaderFlags::Deferred));

	void LightingShaderDescriptors(std::uint32_t a_pass, bool a_deferred, std::uint32_t& a_vertex, std::uint32_t& a_pixel)
	{
		uint vertex = VertexDescriptorFromPass(SetupTechniqueDescriptor(a_pass));
		uint pixel = PixelDescriptorFromPass(SetupTechniqueDescriptor(a_pass));
		// Forced, so the result does not depend on whether the deferred pass runs. The lookup only adds the bit.
		globals::state->ModifyShaderLookup(RE::BSShader::Type::Lighting, vertex, pixel, true);
		if (!a_deferred)
			pixel &= ~kLightingPixelDeferred;
		a_vertex = vertex;
		a_pixel = pixel;
	}

	std::uint32_t SetupTechniqueDescriptor(std::uint32_t a_pass)
	{
		return MaterialPort::TechniqueDescriptor(a_pass, FrameGlobals::Current().material.vanilla);
	}

	std::uint32_t SelectLightingTechnique(std::uint64_t f)
	{
		// The order of BSLightingShaderProperty::GetRenderPasses; later tests win. A technique needs all of its flags.
		static constexpr std::pair<std::uint64_t, std::uint32_t> kTechniques[]{
			{ Bit(Flag::kEnvMap), 1 },
			{ Bit(Flag::kGlowMap), 2 },
			{ Bit(Flag::kParallax), 3 },  // with kParallaxOcclusion, 7 wins below
			{ Bit(Flag::kFace), 4 },
			{ Bit(Flag::kFaceGenRGBTint), 5 },
			{ Bit(Flag::kHairTint), 6 },
			{ Bit(Flag::kParallaxOcclusion), 7 },
			{ Bit(Flag::kMultiTextureLandscape), 8 },
			{ Bit(Flag::kNoLODLandBlend), 19 },
			{ Bit(Flag::kLODLandscape), 18 },
			{ Bit(Flag::kLODObjects), 13 },
			{ Bit(Flag::kHDLODObjects), 15 },
			{ Bit(Flag::kMultiLayerParallax), 11 },
			{ Bit(Flag::kTreeAnim), 12 },
			{ Bit(Flag::kMultiIndexSnow) | Bit(Flag::kProjectedUV), 14 },
			{ Bit(Flag::kEyeReflect), 16 },
		};
		std::uint32_t t = 0;
		for (const auto& [flags, technique] : kTechniques)
			if ((f & flags) == flags)
				t = technique;
		return t;
	}

	std::uint32_t AlphaBlendModeOf(const SceneCapture::AlphaRecord& a_alpha) { return AlphaBlendModeOf(a_alpha.flags); }

	std::uint32_t AlphaBlendModeOf(std::uint16_t a_alphaFlags)
	{
		// NiAlphaProperty::GetSrcBlendMode, GetDestBlendMode: bits 1-4 and 5-8.
		using Function = RE::NiAlphaProperty::AlphaFunction;
		const auto source = static_cast<Function>((a_alphaFlags >> 1) & 0xF);
		const auto dest = static_cast<Function>((a_alphaFlags >> 5) & 0xF);
		if (source == Function::kSrcAlpha && dest == Function::kInvSrcAlpha)
			return 1;
		if ((source == Function::kSrcAlpha && dest == Function::kOne) || (source == Function::kOne && dest == Function::kOne) ||
			(source == Function::kSrcAlpha && dest == Function::kInvDestAlpha))
			return 2;
		if ((source == Function::kZero && dest == Function::kSrcColor) || (source == Function::kDestColor && dest == Function::kZero))
			return 4;
		if (source == Function::kDestColor && dest == Function::kInvSrcAlpha)
			return 3;
		return 0;
	}

	std::uint32_t DrawnBlendModeOf(const SceneCapture::AlphaRecord& a_alpha) { return DrawnBlendModeOf(a_alpha.flags); }

	std::uint32_t DrawnBlendModeOf(std::uint16_t a_alphaFlags)
	{
		if (const std::uint32_t mode = AlphaBlendModeOf(a_alphaFlags))
			return mode;
		using Function = RE::NiAlphaProperty::AlphaFunction;
		const auto source = static_cast<Function>((a_alphaFlags >> 1) & 0xF);
		switch (static_cast<Function>((a_alphaFlags >> 5) & 0xF)) {
		case Function::kZero:
			return source == Function::kOne ? 0u : 1u;
		case Function::kOne:
			return 2;
		case Function::kSrcColor:
			return 4;
		default:
			return 1;
		}
	}

	namespace
	{
		// The stages of DeriveLightingDescriptors, in order. One that can refuse the object returns why, or None to go on.

		void DeriveDecalGroup(const SceneCapture::PropertyRecord& a_property, const SceneCapture::LeafView& a_leaf,
			const AccumulatedPass* a_accumulated, LightingDescriptors& a_out, bool a_layer, std::uint64_t f, bool blending)
		{
			if (a_layer) {
				// Every pass goes in geometry group 2 with hint 12, and AE 106586 draws it after the opaque decals with their state: DCLF's decal group 3,
				// between opaque and blended.
				a_out.decalGroup = 3;
				a_out.decalBlendMode = 0;
				a_out.decalWriteMode = 10;
			} else if (f & (Bit(Flag::kDecal) | Bit(Flag::kDynamicDecal))) {
				// Hint 2 is depth test and write, opaque bias, no blending, alpha property not applied. Hint 3 is depth test only, blended bias, alpha
				// property applied, write mode 1 with kZBufferWrite or else 11. As in GetRenderPasses, it is 3 for a blending alpha property or an alpha
				// below one, its material's or its fade node's, else 2. Neither occludes more than its host, so DCLF draws them in a second pass
				// without depth writes. Both test depth whatever kZBufferTest says, since SetupGeometry applies the depth flags to other passes only.
				if (blending || a_property.materialAlpha < 1.0f || (a_accumulated && a_accumulated->fading)) {
					// Without a blending alpha property, an alpha below one still blends alpha over.
					a_out.decalGroup = 2;
					a_out.decalBlendMode = blending ? DrawnBlendModeOf(*a_leaf.alpha) : 1u;
					a_out.decalWriteMode = (f & Bit(Flag::kZBufferWrite)) ? 1u : 11u;
				} else {
					a_out.decalGroup = 1;
					a_out.decalBlendMode = 0;
					a_out.decalWriteMode = 10;
				}
			}
		}

		void DeriveHeldGroup(LightingDescriptors& a_out, std::uint64_t f)
		{
			// Groups a CS feature replays after the opaque pass, as Terrain Blending does. DCLF draws them in terrain groups 1 and 2, after its opaque and
			// decal groups. The first matching group takes the object. A decal or layer stays in its own group.
			if (a_out.decalGroup)
				return;
			for (const auto& group : Extensions::HeldGroups())
				if ((f & group.propertyFlags) && Extensions::ClassifyInputOn(group.heldWhile)) {
					a_out.terrainGroup = group.group;
					return;
				}
		}

		Ineligible DeriveForward(const SceneCapture::PropertyRecord& a_property, const SceneCapture::LeafView& a_leaf, const AccumulatedPass* a_accumulated,
			LightingDescriptors& a_out, bool a_layer, std::uint64_t f, bool blending)
		{
			const auto* alpha = a_leaf.alpha;
			// One Utility RENDER_NORMAL pass (hint 4) drawn into the refraction normals after the world, none past its LOD fade's end. A material alpha of
			// 0 registers nothing, so it is refused. GetRenderPasses tests refraction before the decal flags, so a refracting decal is not a decal.
			if (f & (Bit(Flag::kRefraction) | Bit(Flag::kTempRefraction))) {
				if (a_layer || a_property.materialAlpha <= 0.0f)
					return Ineligible::Technique;
				a_out.decalGroup = a_out.decalBlendMode = a_out.decalWriteMode = 0;
				a_out.terrainGroup = 0;
				a_out.refraction = true;
				a_out.refractionFalloff = (f & Bit(Flag::kRefractionFalloff)) != 0;
				a_out.refractionClamp = (f & Bit(Flag::kNonProjectiveShadows)) != 0;
				// AE 106599: depth tested and not written, no blending.
				a_out.forward = true;
				a_out.forwardBlendMode = 0;
				a_out.forwardDepthTest = true;
				a_out.forwardDepthWrite = false;
			}

			// Blended geometry (hint 1) and a fading pass (hint 9) draw after the deferred composite, with write mode 11. As in the engine, kZBufferTest
			// and kZBufferWrite decide whether blended geometry tests and writes depth: AE 106585 sets both on, and SetupGeometry (AE 107300) turns off
			// what the property lacks. The engine only tests depth for a fading pass (AE 106584), so faded actors rely on draw order to hide their own
			// back parts. No fixed order hides both hair behind a head and a mouth inside it, so here a fading part writes depth as its opaque pass would.
			const bool fading = a_accumulated && a_accumulated->blendFade && !a_layer;
			const bool translucent = blending || a_property.materialAlpha < 1.0f || fading;
			if (a_out.refraction) {
				// Its state is set above. Alpha property not applied.
			} else if (a_property.blockOut && a_out.decalGroup == 2 && !a_layer) {
				// A blended decal on a block-out host, such as a face's brows, goes with its host (below), where it takes no depth bias and stays out of the
				// holes too.
				a_out.forward = true;
				a_out.forwardBlendMode = a_out.decalBlendMode;
				a_out.forwardDepthTest = a_out.forwardDepthWrite = true;
				a_out.decalGroup = a_out.decalBlendMode = a_out.decalWriteMode = 0;
			} else if (translucent && a_out.decalGroup == 0 && !a_layer && a_out.terrainGroup == 0) {
				// SetupAlphaBlend (AE 108321) uses source-alpha blending for material fades even without NiAlphaProperty blending. Mode 0 would make hidden
				// outfit meshes with alpha 0 draw opaque.
				a_out.forward = true;
				a_out.forwardBlendMode = blending ? DrawnBlendModeOf(*alpha) : 1u;
				a_out.forwardDepthTest = (f & Bit(Flag::kZBufferTest)) != 0;
				a_out.forwardDepthWrite = (f & Bit(Flag::kZBufferWrite)) != 0;
			} else if (a_property.blockOut && a_out.decalGroup == 0 && !a_layer && a_out.terrainGroup == 0) {
				// Effect data with a block-out texture cuts holes into its host. The engine (AE 106584, groups 11 and 12) keeps such a host out of the
				// Z-prepass and draws it opaque after the water: first the holes' depth, a little nearer than the host, then the membrane, then the
				// host, which fails its depth test in the holes. MenuScenesMembranes.cpp draws the first two.
				a_out.forward = true;
				a_out.forwardBlendMode = 0;
				a_out.forwardWriteMode = kBlockOutHostWriteMode;
				a_out.forwardDepthTest = (f & Bit(Flag::kZBufferTest)) != 0;
				a_out.forwardDepthWrite = (f & Bit(Flag::kZBufferWrite)) != 0;
			} else if (blending && a_out.decalGroup != 2 && !a_layer) {
				return Ineligible::AlphaBlend;
			}
			return Ineligible::None;
		}

		// As GetRenderPasses builds it.
		Ineligible DeriveRenderPassDescriptor(const SceneCapture::PropertyRecord& a_property, const SceneCapture::LeafView& a_leaf, LightingDescriptors& a_out,
			std::uint64_t f)
		{
			const std::uint32_t technique = SelectLightingTechnique(f);
			if (!IsSupportedTechnique(technique))
				return Ineligible::Technique;

			std::uint32_t d = technique << 24;
			// Without colours in the mesh the shader takes white.
			if ((f & Bit(Flag::kVertexColors)) && a_leaf.VertexColors())
				d |= Bit(LightingFlag::VC);
			// GetRenderPasses copies kSkinned into bit 1 even without a skin. Static fish and buckets carry it. The snow conditions add bits 19 and 21 on
			// top, which are not derived.
			static constexpr std::pair<std::uint64_t, LightingFlag> kCopied[]{
				{ Bit(Flag::kSkinned), LightingFlag::Skinned },
				{ Bit(Flag::kProjectedUV), LightingFlag::ProjectedUV },
				{ Bit(Flag::kModelSpaceNormals), LightingFlag::ModelSpaceNormals },
				{ Bit(Flag::kSpecular) | Bit(Flag::kMultiIndexSnow), LightingFlag::Specular },
				{ Bit(Flag::kSoftLighting), LightingFlag::SoftLighting },
				{ Bit(Flag::kRimLighting), LightingFlag::RimLighting },
				{ Bit(Flag::kBackLighting), LightingFlag::BackLighting },
				{ Bit(Flag::kAnisotropicLighting), LightingFlag::AnisoLighting },
				{ Bit(Flag::kCharacterLighting), LightingFlag::CharacterLight },
			};
			for (const auto& [any, copied] : kCopied)
				if (f & any)
					d |= Bit(copied);
			// GetRenderPasses (AE 106516) gives every decal without kMultiIndexSnow DoAlphaTest, whatever its alpha property.
			if (a_leaf.AlphaTesting() ||
				((f & (Bit(Flag::kDecal) | Bit(Flag::kDynamicDecal))) && !(f & Bit(Flag::kMultiIndexSnow))))
				d |= Bit(LightingFlag::DoAlphaTest);
			// The world map puts kMenuScreen on distant land and objects for its own look.
			if ((f & Bit(Flag::kMenuScreen)) && (f & (Bit(Flag::kLODLandscape) | Bit(Flag::kLODObjects) | Bit(Flag::kHDLODObjects))))
				d |= Bit(LightingFlag::WorldMap);

			// GetRenderPasses hooks, such as TruePBR swapping Specular for TruePbr.
			const Api::LightingJoinView view{ a_property, a_leaf, a_leaf.node ? a_leaf.node->facts : Extensions::ReferenceFactsNone(), a_property.contributorBits };
			a_out.derivedPass = Api::DeriveLightingPass(d, view);
			return Ineligible::None;
		}
	}

	Ineligible DeriveLightingDescriptors(const SceneCapture::PropertyRecord& a_property, const SceneCapture::LeafView& a_leaf,
		const AccumulatedPass* a_accumulated, LightingDescriptors& a_out, bool a_layer)
	{
		std::uint64_t f = a_property.flags;

		// Blending on, SrcAlpha, InvSrcAlpha: alpha 0 then leaves the target as it is. An alpha test alone proves nothing, since a threshold of 0
		// passes alpha 0.
		constexpr std::uint16_t kBlendMask = 0x1FF, kBlendsByAlpha = 1 | (6 << 1) | (7 << 5);
		if (!a_layer && a_property.emptyOverlay && (f & Bit(Flag::kSkinned)) && a_leaf.alpha && (a_leaf.alpha->flags & kBlendMask) == kBlendsByAlpha) {
			a_out.derivedPass = kNotDerived;
			return Ineligible::EmptyOverlay;
		}

		const bool blending = a_leaf.AlphaBlending();
		DeriveDecalGroup(a_property, a_leaf, a_accumulated, a_out, a_layer, f, blending);
		// kSkinned selects the SKINNED permutation. A shape flagged without a skin has no bones: the engine draws it with the last skin's. Here it is
		// a rigid shape, drawn where its node puts it.
		if (!a_leaf.Skinned())
			f &= ~Bit(Flag::kSkinned);
		DeriveHeldGroup(a_out, f);
		if (const Ineligible reason = DeriveForward(a_property, a_leaf, a_accumulated, a_out, a_layer, f, blending); reason != Ineligible::None)
			return reason;

		// For an object whose LOD fades have not run out. The draw does the fades, so this is the same at every distance.
		if (const Ineligible reason = DeriveRenderPassDescriptor(a_property, a_leaf, a_out, f); reason != Ineligible::None)
			return reason;
		std::uint32_t d = a_out.derivedPass;
		if (a_accumulated) {
			// A registered pass gives only kRegisteredPassBits, and StaticShadowBits the shadow bits. A layer's pass has none of those, because the
			// registrations write light masks on the main property alone (AE 106567).
			d = (d & ~kRegisteredPassBits) | (a_accumulated->technique & kRegisteredPassBits) | (a_layer ? 0u : StaticShadowBits(a_leaf, false, &a_property)) |
			    SunlitInteriorBits();
			// Screen-door fade: Lighting.hlsl discards against a 4x4 pattern, so the object stays opaque and the Z-prepass dithers identically.
		}

		a_out.rawVertex = VertexDescriptorFromPass(SetupTechniqueDescriptor(d));
		a_out.rawPixel = PixelDescriptorFromPass(SetupTechniqueDescriptor(d));
		std::uint32_t vertex = 0, pixel = 0;
		// Forward epoch draws have no Deferred bit, like the engine's blended draws after the composite.
		LightingShaderDescriptors(d, !a_out.forward, vertex, pixel);

		a_out.technique = (d >> 24) & 0x3f;
		a_out.pass = d;
		a_out.projectedUV = (d & Bit(LightingFlag::ProjectedUV)) != 0;
		a_out.vertex = vertex;
		a_out.pixel = pixel;
		return Ineligible::None;
	}

	Api::FrameValueItemClass PaletteItemClassOf(const SceneCapture::LeafView& a_leaf)
	{
		if (!a_leaf.geometry || a_leaf.Skinned())
			return Api::FrameValueItemClass::None;
		const auto itemClass = Extensions::GeometryItemClassOn(a_leaf.Type());
		if (itemClass == Api::FrameValueItemClass::None)
			return itemClass;
		const auto& p = a_leaf.geometry->particles;
		// A type that sizes its own block has one when it gave units.
		if (Extensions::GeometryTypeContributionOf(a_leaf.Type()).paletteUnits)
			return p.palette ? itemClass : Api::FrameValueItemClass::None;
		return p.system && p.data && p.capacity > 0 ? itemClass : Api::FrameValueItemClass::None;
	}
}
