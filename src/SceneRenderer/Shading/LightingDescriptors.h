#pragma once

// Ports of the engine's pass and descriptor selection. Pure functions of the capture records, except LayerPropertyOf and LodFadeNodeOf,
// which read the engine and may be called only where that is allowed: in a hook, a capture or a sampling job, or for a menu's objects.

#include <array>
#include <cstdint>
#include <string_view>

#include "SceneRenderer/Api/FrameValues.h"
#include "SceneRenderer/Scene/Model/Records.h"
#include "SceneRenderer/Shading/LodFade.h"

namespace SceneRenderer::SceneCapture
{
	struct PropertyRecord;
	struct LeafView;
	struct AlphaRecord;
}

namespace SceneRenderer
{
	enum class Ineligible : std::uint8_t
	{
		None,
		NotTriShape,        // BSDynamicTriShape, LOD shapes, ...
		NoRendererData,     // no GPU buffers yet
		NotLightingShader,  // effect, water, sky, grass, ...
		Technique,          // technique outside the supported set
		AlphaBlend,
		Hidden,
		UnstableBuffer,  // a buffer the render graph cannot make stable (the game can map it)
		SkinShape,       // a skin the skinned path does not take, such as one with too many bones
		Billboard,       // under an NiBillboardNode. Only a parent reason, never a verdict.
		Switch,          // under an NiSwitchNode that does not select it
		MultiIndex,      // BSMultiIndexTriShape: its main pass is the engine's (the snow layer), its shadow a tri-shape's
		EffectVariant,   // an effect permutation not ported
		WaterVariant,    // water the port does not draw: wading, a skin, or any without Light Limit Fix
		EmptyOverlay,    // a RaceMenu overlay layer with nothing on it, whose draw changes no pixel
		Count
	};

	constexpr std::array<std::string_view, static_cast<std::size_t>(Ineligible::Count)> kIneligibleNames{
		"eligible",
		"not-trishape",
		"no-renderer-data",
		"not-lighting-shader",
		"technique",
		"alpha-blend",
		"hidden",
		"unstable-buffer",
		"skin-shape",
		"billboard",
		"switch",
		"multi-index",
		"effect-variant",
		"water-variant",
		"empty-overlay",
	};

	/** @brief The engine's alphaBlendWriteMode for the blended group (AE 106584). */
	inline constexpr std::uint32_t kForwardWriteMode = 11;

	struct LightingDescriptors
	{
		std::uint32_t technique = 0;  // descriptor bits 24-29, as GetRenderPasses selects it
		std::uint32_t pass = 0;       // BSRenderPass::passEnum - 0x4800002D, before the VS/PS split
		std::uint32_t vertex = 0;
		std::uint32_t pixel = 0;
		std::uint32_t rawVertex = 0;  // what BeginTechnique receives, before State::ModifyShaderLookup
		std::uint32_t rawPixel = 0;
		std::uint32_t derivedPass = 0;  // or kNotDerived
		// 1 for hint 2 (opaque), 2 for hint 3 (blended), with the blend modes the engine leaves for them.
		std::uint32_t decalGroup = 0;
		std::uint32_t decalBlendMode = 0;
		std::uint32_t decalWriteMode = 0;
		// An opaque object drawn in decal group 1, without depth bias.
		bool opaqueInDecalGroup = false;
		// Terrain Blending's: 1 kMultiTextureLandscape, 2 kNoTransparencyMultiSample.
		std::uint32_t terrainGroup = 0;
		// A blended object of the forward epoch.
		bool forward = false;
		std::uint32_t forwardBlendMode = 0;
		std::uint32_t forwardWriteMode = kForwardWriteMode;
		bool forwardDepthTest = false, forwardDepthWrite = false;
		bool wireframe = false;
		// Whatever the property's kTwoSided, for a port whose quads always face the camera.
		bool twoSided = false;
		// For a first-person effect decal drawn forward.
		std::uint32_t forwardDecalGroup = 0;
		// Drawn as GetRenderPasses' Utility RENDER_NORMAL pass, never with its Lighting descriptors.
		bool refraction = false;
		bool refractionFalloff = false, refractionClamp = false;
		// A material port's object kind, 0 for Lighting.
		std::uint8_t port = 0;
		// For its program family's spare bits.
		std::uint8_t familyKeyBits = 0;
		// Needs the per-object texture matrix, pixel parameters and projected textures.
		bool projectedUV = false;
	};

	inline constexpr std::uint32_t kNotDerived = ~0u;

	/** @brief Taken from a registered pass: DoAlphaTest, which also follows an early-Z global, screen-door fade, and the snow bits. */
	inline constexpr std::uint32_t kRegisteredPassBits = (1u << 20) | (1u << 23) | (1u << 19) | (1u << 21);
	/** @brief GetRenderPasses' shadow bits that don't depend on lights (AE 106516). DefShadow alone makes the technique bind the shadow mask. */
	std::uint32_t StaticShadowBits(const SceneCapture::LeafView& a_leaf, bool a_settled, const SceneCapture::PropertyRecord* a_property = nullptr);
	inline constexpr std::uint32_t kShadowDirBit = 0x2000u;
	/** @brief The sun's bit in a sunlit interior, else 0. The engine's light selection leaves it out there, and the sun would shine through walls. */
	std::uint32_t SunlitInteriorBits();
	/** @brief A BSMultiIndexTriShape's additional property (AE 106570). Null without a second index list. */
	RE::BSShaderProperty* LayerPropertyOf(const RE::BSGeometry& a_geometry);
	inline constexpr std::uint32_t kShadowBits = 0x61c0u;  // with the shadow light count

	/** @brief Render thread. */
	LodFadeFrame SampleLodFadeFrame();
	/** @brief Render thread. */
	DecalFadeFrame SampleDecalFadeFrame();
	inline constexpr std::uint32_t kLodFadeSpecular = 1u << 4;  // MaterialData.y
	inline constexpr std::uint32_t kLodFadeEnvmap = 1u << 5;    // MaterialData.x
	inline constexpr std::uint32_t kLodFadeSsr = 1u << 6;       // SSRParams.w (render flag 2 clear)
	/** @brief The fade node's centre, and in w the LOD type with kLodFadeHeld (no fades apply) and kLodFadeDecal. w < 0 without a node, or
	 *  kLodFadeNodeless for a decal. A node off a_geometry's chain counts as none (Lifetime::FadeNodeOf). */
	std::array<float, 4> LodFadeNodeOf(const RE::NiAVObject& a_geometry, const RE::BSShaderProperty* a_property);
	/** @brief The same from values. a_centre is null without a node. */
	std::array<float, 4> LodFadeNodeRow(std::uint64_t a_propertyFlags, const float* a_centre, std::uint8_t a_lodTypeByte, bool a_ignoreFade, bool a_lighting);

	std::uint32_t SelectLightingTechnique(std::uint64_t a_flags);
	/** @brief A pass's batch list within its group, as the engine's registration picks it. */
	inline std::uint32_t SubPassOf(bool a_alphaTesting, std::uint64_t a_propertyFlags)
	{
		constexpr std::uint64_t kFlagList4 = 1ull << 54;
		constexpr std::uint64_t kFlagList2 = 1ull << 36;
		if (a_propertyFlags & kFlagList4)
			return 4;
		return ((a_propertyFlags & kFlagList2) ? 2u : 0u) | (a_alphaTesting ? 1u : 0u);
	}
	/** @brief As SetupTechnique (AE 107297) changes it: LODLandNoise and ParallaxOcc fall back unless their globals (AE 390937, 391632) are set. */
	std::uint32_t SetupTechniqueDescriptor(std::uint32_t a_pass);
	/** @brief SetupTechnique's VS/PS split, then State::ModifyShaderLookup. */
	void LightingShaderDescriptors(std::uint32_t a_pass, bool a_deferred, std::uint32_t& a_vertex, std::uint32_t& a_pixel);
	/** @brief The G-buffer variant. */
	inline constexpr std::uint32_t kLightingPixelDeferred = 1u << 4;
	/** @brief Whether the water reflection's cube map draws this technique. */
	inline constexpr bool LodLightingTechnique(std::uint32_t a_passDescriptor)
	{
		const std::uint32_t technique = (a_passDescriptor >> 24) & 0x3f;
		return technique == 9 || technique == 13 || technique == 15 || technique == 18;
	}
	constexpr std::array<std::string_view, 20> kLightingTechniqueNames{ "none", "envmap", "glowmap", "parallax", "facegen",
		"facegenRGBTint", "hair", "parallaxOcc", "MTLand", "LODLand", "snow", "multilayerParallax", "treeAnim", "LODObjects",
		"multiIndexSparkle", "LODObjectHD", "eye", "cloud", "LODLandNoise", "MTLandLODBlend" };
	inline constexpr std::uint32_t kLightingTechniqueHair = 6;
	static_assert(kLightingTechniqueNames[kLightingTechniqueHair] == "hair");
	constexpr std::uint32_t LightingTechniqueOf(std::uint32_t a_passDescriptor) { return (a_passDescriptor >> 24) & 0x3f; }
	inline std::string_view LightingTechniqueName(std::uint32_t a_technique)
	{
		return a_technique < kLightingTechniqueNames.size() ? kLightingTechniqueNames[a_technique] : "?";
	}

	/** @brief A member's main pass, as GetRenderPasses would register it. */
	struct AccumulatedPass
	{
		std::uint32_t technique = 0;  // key minus the Lighting base
		std::uint32_t subPass = 0;    // batch list 0-4. The renderer alpha-tests 1, 3 and 4.
		// The technique carries the sun's bits, which the GPU drops on a cascade miss.
		bool sunTest = false;
		// Only while its fade node fades. Another pass follows when the fade settles.
		bool fading = false;
		// The engine's fading pass (BlendFading), drawn blended just before the blended list.
		bool blendFade = false;
		// Under a fade root: the distance BuildDraws tests, or 0 for none.
		float fadeDistance = 0.0f;
		// A tree: BuildDraws applies BSTreeNode::OnVisible's height test.
		bool heightTest = false;
	};

	/** @brief A pass's derived descriptor with its inputs. */
	struct MembershipDerived
	{
		const void* property = nullptr;
		const void* material = nullptr;
		std::uint64_t flags = 0;
		bool vertexColors = false;
		std::uint32_t derivedPass = kNotDerived;

		bool operator==(const MembershipDerived&) const = default;
	};

	inline constexpr std::uint32_t kPassDoAlphaTest = 1u << 20;
	inline constexpr std::uint32_t kPassAdditionalAlphaMask = 1u << 23;  // screen-door fade
	inline constexpr std::uint32_t kPassProjectedUV = 1u << 15;

	/** @brief SetupGeometry writes no projected-UV constants for Hair, so the engine draws with stale ones. DCLF draws it without projection. */
	inline bool HairProjection(std::uint32_t a_descriptor)
	{
		return LightingTechniqueOf(a_descriptor) == kLightingTechniqueHair && (a_descriptor & kPassProjectedUV) != 0;
	}

	/**
	 * @brief The descriptor to draw with. The lists that the renderer alpha-tests always have DoAlphaTest, since GetRenderPasses' own bit flickers
	 * there. In the other lists only decals have it, as GetRenderPasses gives it to them without an alpha test. Their reference is 0, which
	 * discards nothing.
	 */
	inline std::uint32_t DrawnPassDescriptor(std::uint32_t a_descriptor, std::uint32_t a_subPass)
	{
		if (HairProjection(a_descriptor))
			a_descriptor &= ~kPassProjectedUV;
		return (a_subPass == 1 || a_subPass == 3 || a_subPass == 4) ? (a_descriptor | kPassDoAlphaTest) : a_descriptor;
	}

	/** @brief Whether GetRenderPasses (AE 106516) gives the main pass hint 9, so a fading object is drawn blended, without shadow bits. */
	bool BlendFading(const SceneCapture::LeafView& a_leaf, const SceneCapture::PropertyRecord* a_property);

	/** @brief Whether GetRenderPasses blends an opaque decal because its fade node is fading. */
	bool DecalFading(const SceneCapture::LeafView& a_leaf, const SceneCapture::PropertyRecord* a_property);

	/**
	 * @brief The engine's main pass descriptors, without running GetRenderPasses. Camera-independent.
	 * @param a_accumulated This frame's accumulated pass, or null. Supplies kRegisteredPassBits.
	 * @param a_layer a_property is the geometry's layer.
	 */
	Ineligible DeriveLightingDescriptors(const SceneCapture::PropertyRecord& a_property, const SceneCapture::LeafView& a_leaf,
		const AccumulatedPass* a_accumulated, LightingDescriptors& a_out, bool a_layer = false);

	/** @brief alphaBlendMode as BSShader's alpha setup picks it (AE 108321), or 0 for pairs it leaves alone. */
	std::uint32_t AlphaBlendModeOf(const SceneCapture::AlphaRecord& a_alpha);

	std::uint32_t AlphaBlendModeOf(std::uint16_t a_alphaFlags);

	/** @brief AlphaBlendModeOf, but with the closest engine mode for a pair the setup leaves alone. The engine draws those with whatever mode came before. */
	std::uint32_t DrawnBlendModeOf(const SceneCapture::AlphaRecord& a_alpha);

	std::uint32_t DrawnBlendModeOf(std::uint16_t a_alphaFlags);

	/** @brief kParticles or kStripParticles. */
	inline constexpr bool ParticleGeometryType(std::uint8_t a_type) { return a_type == 1 || a_type == 2; }
	/** @brief kMultiIndexTriShape or kLODMultiIndexTriShape, with a second index list and property for the layer. */
	inline constexpr bool MultiIndexGeometryType(std::uint8_t a_type) { return a_type == 6 || a_type == 7; }
	/** @brief kMeshLODTriShape or kLODMultiIndexTriShape, with triangle counts for three levels. */
	inline constexpr bool LevelGeometryType(std::uint8_t a_type) { return a_type == 5 || a_type == 6; }
	/** @brief kLines or kDynamicLines. */
	inline constexpr bool LineGeometryType(std::uint8_t a_type) { return a_type == 12 || a_type == 13; }
	/** @brief kDynamicTriShape or kDynamicLines, whose positions are CPU data beside a static vertex buffer. */
	inline constexpr bool DynamicGeometryType(std::uint8_t a_type) { return a_type == 4 || a_type == 13; }
	/** @brief Whether the engine draws a_type only from its renderer data's buffers. Not so for dynamic and instanced shapes. */
	inline constexpr bool IndexedGeometryType(std::uint8_t a_type) { return a_type == 3 || (a_type >= 5 && a_type <= 9) || a_type == 12; }
	/** @brief Only a skinless leaf captured as a complete particle system has a class. */
	Api::FrameValueItemClass PaletteItemClassOf(const SceneCapture::LeafView& a_leaf);
}
