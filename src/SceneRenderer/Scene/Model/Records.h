#pragma once

// The scene's records, written by the coordinator and read by the render thread's builds and the shaders, whose HLSL layouts must match.

#include "RenderGraph/BufferRef.h"
#include "SceneRenderer/Api/ProgramKey.h"
#include <algorithm>
#include <ankerl/unordered_dense.h>
#include <array>
#include <bit>
#include <cstdint>
#include <type_traits>

struct ID3D11Buffer;

namespace SceneRenderer
{
	/** @brief GPU layout, 16-byte aligned with no implicit padding. */
	struct ObjectRecord
	{
		// FrameValues samples the placement into the frame's rows.
		std::uint32_t geometryIndex;
		std::uint32_t materialIndex;
		std::uint32_t pipelineIndex;
		std::uint32_t flags;  // ObjectFlags, alpha-test threshold in bits 8-15
	};
	static_assert(sizeof(ObjectRecord) == 16);

	enum ObjectFlags : std::uint32_t
	{
		kObjectAlphaTest = 1u << 0,  // reference = threshold / 255
		kObjectTwoSided = 1u << 1,
		kObjectSuppressExternalEmittance = 1u << 2,  // ExtraShaderDescriptors::SuppressExternalEmittance
		// 1u << 3 and 1u << 6 belong to features (kFeatureObjectFlags).
		// Rows at boneOffset and previousBoneOffset: a skin's palette or a particle member's quads. kObjectSkinned in the shaders.
		kObjectPaletteBlock = 1u << 4,
		// A culling candidate only. Its materialIndex and pipelineIndex must not be read, since the tables may be empty.
		kObjectNoBindings = 1u << 5,
		// Never an occluder. Drawn after the opaque draws in its group's order (bits 20-21).
		kObjectDecal = 1u << 7,
		kObjectAlphaThresholdShift = 8,
		// Alpha-tested and blended. The depth pass uses its own alpha reference.
		kObjectAlphaBlended = 1u << 17,
		// Has extra rows at BindlessObject::extraOffset, for ProjectedUV and MTLand.
		kObjectProjectedUV = 1u << 18,
		kObjectLandBlend = 1u << 19,
		kObjectDecalGroupShift = 20,
		// Without kObjectDecal, a terrain group while Terrain Blending holds the terrain: 1 is a landscape block, 2 a no-transparency mesh
		// drawn after it with depth EQUAL.
		kObjectTerrainGroupShift = kObjectDecalGroupShift,
		// The engine draws no shadow pass for it, so no shadow view may take it.
		kObjectNoShadow = 1u << 22,
		// Under a node the world map hides (kCullMapHides).
		kObjectMapHidden = 1u << 23,
		// For the shadow epochs alone. Always with kObjectNoBindings.
		kObjectShadowOnly = 1u << 24,
		// A free slot. Always with kObjectNoBindings and kObjectNoShadow, so loops that skip those skip it too.
		kObjectFree = 1u << 25,
		// BuildDraws tests its bound against the cascades and sets kObjectSunMiss on a miss, as GetRenderPasses would.
		kObjectSunTest = 1u << 26,
		// Not drawn where BSFadeNode::OnVisible would snap its fade to 0.
		kObjectFadeTest = 1u << 27,
		// Not drawn where BSTreeNode::OnVisible's height test would drop it.
		kObjectHeightTest = 1u << 28,
		// Gets only the local shadow lights that take landscape (BSShadowLight +0x61).
		kObjectLandscapeLights = 1u << 29,
		// Bound by scene membership, as every record with bindings is.
		kObjectMember = 1u << 30,
		// A blended Lighting object, never an occluder. Sorted back to front at the engine's blended point (AE 106585).
		kObjectForward = 1u << 31,
	};

	/** @brief Checked in Features/Manifest.cpp. Bits 27 and 28, the root test's, are named in the enum above. */
	inline constexpr std::uint32_t kFeatureObjectFlags = (1u << 3) | (1u << 6) | (1u << 27) | (1u << 28);

	/** @brief In a draw's object-index word: the draw misses every sun cascade. */
	inline constexpr std::uint32_t kObjectSunMiss = 1u << 31;
	// The draw's local shadow lights in the same word, above the index, as Light Limit Fix's ShadowBitMask.
	inline constexpr std::uint32_t kObjectLocalShadowShift = 26;
	inline constexpr std::uint32_t kObjectIndexMask = (1u << kObjectLocalShadowShift) - 1;

	/** @brief A stream row holds a float4 per vertex for the second vertex stream, as BSDynamicTriShape::dynamicData. */
	inline constexpr std::uint32_t kNoStreamRow = ~0u;

	/** @brief LandBlendParams, TextureProj x3, ProjectedUVParams x3. */
	inline constexpr std::uint32_t kExtraRows = 7;
	inline constexpr std::uint32_t kExtraRowLandBlend = 0;
	inline constexpr std::uint32_t kExtraRowTextureProj = 1;
	inline constexpr std::uint32_t kExtraRowProjectedParams = 4;
	inline constexpr std::uint32_t kNoExtraRows = ~0u;

	/**
	 * @brief An actor's hidden part, such as the player's body in first person. Only focus views draw it, since the engine registers the
	 * focus subtree whole. No other shadow-only record has kObjectDecal.
	 */
	inline constexpr std::uint32_t kObjectFocusOnly = kObjectShadowOnly | kObjectDecal;
	inline constexpr bool ObjectFocusOnly(std::uint32_t a_flags) { return (a_flags & kObjectFocusOnly) == kObjectFocusOnly; }

	inline constexpr std::uint32_t ObjectDecalGroup(std::uint32_t a_flags) { return (a_flags & kObjectDecal) ? (a_flags >> kObjectDecalGroupShift) & 3u : 0u; }
	inline constexpr std::uint32_t ObjectTerrainGroup(std::uint32_t a_flags) { return (a_flags & kObjectDecal) ? 0u : (a_flags >> kObjectTerrainGroupShift) & 3u; }

	inline constexpr std::uint32_t kNoNextRange = ~0u;
	// What an object draws of its geometry slot (Tables::drawnRanges), as BuildDrawsCS.hlsl reads it. 0 is the whole mesh.
	/** @brief The low bits count the slots linked by nextRange (object LOD's shown segments). None of them draws nothing. */
	inline constexpr std::uint32_t kRangeChain = 1u << 15;
	/** @brief A LOD skin: fade level n draws the first lodEnds of the mesh. Low bit n is set when level n+1 draws more than level n. */
	inline constexpr std::uint32_t kRangeLod = 1u << 14;
	inline constexpr std::uint32_t kRangeChainCount = kRangeLod - 1;
	/** @brief The slots a decal takes. */
	inline constexpr std::uint32_t RangeSlots(std::uint32_t a_ranges) { return a_ranges & kRangeChain ? std::max(a_ranges & kRangeChainCount, 1u) : 1u; }
	/** @brief The most draws a view makes of it. A LOD skin that crosses levels also draws the cross-fade copy. */
	inline constexpr std::uint32_t RangeDraws(std::uint32_t a_ranges)
	{
		return a_ranges & kRangeChain ? a_ranges & kRangeChainCount : a_ranges & kRangeLod ? 2u :
		                                                                                     1u;
	}

	/** @brief By BSGraphics::TriShape. The buffers are the game's. */
	struct GeometryBuffers
	{
		ID3D11Buffer* vertexBuffer = nullptr;
		ID3D11Buffer* indexBuffer = nullptr;
		std::uint64_t vertexDesc = 0;
		std::uint32_t vertexStride = 0;
		std::uint32_t vertexCount = 0;
		std::uint32_t indexCount = 0;
		std::uint32_t firstIndex = 0;
		// 0 when the render graph is off.
		std::uint64_t vertexAddress = 0;
		std::uint64_t indexAddress = 0;
		RenderGraph::BufferRef vertexRef;
		RenderGraph::BufferRef indexRef;
		std::uint64_t vertexBytes = 0;
		std::uint64_t indexBytes = 0;
		std::uint64_t indexContents = 0;         // the lease's contents: unique per buffer, kept over a move, new after a write, 0 without a lease
		std::array<std::uint32_t, 2> lodEnds{};  // index counts at LOD levels 1 and 2. Level 3 draws them all
		// The next shown range's slot (object LOD).
		std::uint32_t nextRange = kNoNextRange;
	};

	/** @brief Light Limit Fix's room index, or -1. */
	struct ObjectAncestorValue
	{
		std::int32_t value = -1;
	};

	/** @brief The permutation buffer (b4) as BeginTechnique and the SetupGeometry hooks leave it, without the per-object bits. */
	struct PipelinePermutation
	{
		std::uint32_t vertexShaderDescriptor = 0;  // as BeginTechnique receives it
		std::uint32_t pixelShaderDescriptor = 0;   // the bits the shader lookup dropped
		std::uint32_t extraShaderDescriptor = 0;
		std::uint32_t extraFeatureDescriptor = 0;
	};

	struct PipelineKey : Api::ProgramKey
	{
		// PipelinePermutation's first two words. The pulled stages are compiled for them (ProgramId::Of).
		std::uint32_t runtimeVertex = 0;
		std::uint32_t runtimePixel = 0;

		bool operator==(const PipelineKey&) const = default;
	};
	// Hashed as bytes.
	static_assert(std::has_unique_object_representations_v<PipelineKey> && sizeof(PipelineKey) == 32);

	/** @brief A key space of its own: a caster's Utility technique does not follow its Lighting descriptors. */
	struct ShadowPipelineKey
	{
		std::uint32_t technique = 0;    // mode bits included
		std::uint32_t rasterFlags = 0;  // kRasterTwoSided
		std::uint64_t vertexLayout = 0;
		std::uint32_t viewState = 0;  // the view's rasterizer state id, 0 for a caster's base key
		std::uint32_t reserved = 0;   // hashed as bytes: no padding

		bool operator==(const ShadowPipelineKey&) const = default;
	};
	static_assert(std::has_unique_object_representations_v<ShadowPipelineKey>);

	/**
	 * @brief Keeps the bits a depth-only output depends on, so more casters share a pipeline. Must match package/Shaders/Utility.hlsl.
	 * Occlusion map techniques stay whole.
	 */
	inline std::uint32_t CanonicalShadowTechnique(std::uint32_t a_technique)
	{
		constexpr std::uint32_t kVc = 1u << 0, kTexture = 1u << 1, kSkinned = 1u << 2, kNormals = 1u << 3, kNoDefine = 0x70u, kAlphaTest = 1u << 7,
								kRenderDepth = 1u << 13, kRenderShadowmap = 1u << 14, kTreeAnim = 1u << 26, kLodObject = 1u << 27;
		if ((a_technique & kRenderShadowmap) == 0 || (a_technique & kRenderDepth) != 0)
			return a_technique;
		std::uint32_t technique = a_technique & ~kNoDefine;
		const bool vc = (technique & kVc) != 0, normals = (technique & kNormals) != 0, treeAnim = (technique & kTreeAnim) != 0;
		if ((technique & kAlphaTest) == 0) {
			technique &= ~(kTexture | kLodObject);
			if (!(vc && normals && treeAnim))
				technique &= ~(kVc | kNormals | kTreeAnim);
		} else if (!(vc && treeAnim)) {
			technique &= ~kNormals;
			if (!treeAnim)
				technique |= kVc;
		}
		return technique | kSkinned;
	}

	/**
	 * @brief A caster that views without culling (Extensions::CasterCulling) still cull. Only in a key slot's technique, never a pipeline's.
	 * It is Utility's fog of war bit, which no caster has.
	 */
	inline constexpr std::uint32_t kShadowKeepsCulling = 1u << 28;

	/** @brief Hashes a key's bytes, so the key must have no padding. */
	template <class Key>
	struct BytesHash
	{
		static_assert(std::has_unique_object_representations_v<Key>);
		using is_avalanching = void;
		std::uint64_t operator()(const Key& a_key) const noexcept
		{
			return ankerl::unordered_dense::detail::wyhash::hash(&a_key, sizeof(a_key));
		}
	};

	using ShadowPipelineKeyHash = BytesHash<ShadowPipelineKey>;

	/**
	 * @brief The buffers belong in the key because the scene holds them but not the TriShape: one that a plugin swaps out can be freed while
	 * an object still draws its buffers, and another shape's TriShape made at its address. So do the level ends, which are the shape's own: two
	 * shapes on one TriShape can differ in them.
	 */
	struct GeometryKey
	{
		const void* shape = nullptr;  // or the key of a range, a second index list or a palette
		const void* vertexBuffer = nullptr;
		const void* indexBuffer = nullptr;
		std::array<std::uint32_t, 2> lodEnds{};
		bool operator==(const GeometryKey&) const = default;
	};

	using GeometryKeyHash = BytesHash<GeometryKey>;

	using PipelineKeyHash = BytesHash<PipelineKey>;

	/**
	 * @brief Decal, terrain and forward keys carry indices of the engine's state objects, which DrawPipelines reads back from the engine's
	 * tables (EngineStates.h).
	 *
	 * A key is hashed and written to the pack's manifest as words, so its bits have fixed places. Some mean different things by key
	 * family, and the Raster* functions below read those by the family:
	 *
	 * bit   Lighting key            Effect or particle key   refraction key (kRasterRefraction)
	 * 20    kRasterHairNormalFlow   kRasterSourceAlphaBlend  kRasterRefractionLines
	 * 21-23 Api::LightingKeyBitsOf  the family's own         none
	 * 30    kRasterWireframe        kRasterWireframe         kRasterRefractionFalloff
	 * 31    kRasterLines            kRasterLines             kRasterRefractionClamp
	 *
	 * RasterStateBits leaves out the bits that are no engine state index: the nudge, the shader families, wireframe and lines.
	 */
	enum PipelineRasterFlags : std::uint32_t
	{
		kRasterTwoSided = 1u << 0,
		kRasterDecalGroupShift = 1,  // 2 bits: ObjectDecalGroup
		// Moves the decal toward the eye and draws its depth bias.
		kRasterDecalNudge = 1u << 3,
		// 4 bits: rasterStateDepthBiasMode, for a kRasterDecalNudge key.
		kRasterDepthBiasShift = 4,
		kRasterBlendModeShift = 8,  // 3 bits: alphaBlendMode (0-6)
		kRasterAlphaToCoverage = 1u << 11,
		kRasterWriteModeShift = 12,  // 4 bits: alphaBlendWriteMode (0-12)
		kRasterBlendExtra = 1u << 16,
		kRasterEffect = 1u << 17,
		kRasterWater = 1u << 18,
		kRasterParticleShader = 1u << 19,
		// Linear Lighting decodes its alpha (State::ExtraShaderDescriptors::SourceAlphaBlend). Several blend functions share a blend mode,
		// so the mode cannot tell it.
		kRasterSourceAlphaBlend = 1u << 20,
		// The hair's normal map also holds the flow (State::ExtraShaderDescriptors::HairNormalFlow). It only keeps the keys apart.
		kRasterHairNormalFlow = kRasterSourceAlphaBlend,
		// 3 bits.
		kRasterLightingSpareShift = 21,
		// 2 bits. Group 1 blends with depth LESS_EQUAL and writes. Group 2 does not blend and tests EQUAL.
		kRasterTerrainGroupShift = 24,
		// Drawn after the deferred composite onto the main target and the TAA mask, with the engine's blend and write modes.
		kRasterForward = 1u << 26,
		kRasterForwardDepthTest = 1u << 27,
		kRasterForwardDepthWrite = 1u << 28,
		// Always with kRasterForward. Draws Utility RENDER_NORMAL into the refraction normals.
		kRasterRefraction = 1u << 29,
		kRasterRefractionFalloff = 1u << 30,
		kRasterRefractionClamp = 1u << 31,
		// The triangles' edges alone.
		kRasterWireframe = kRasterRefractionFalloff,
		// The index list holds lines.
		kRasterLines = kRasterRefractionClamp,
		kRasterRefractionLines = kRasterSourceAlphaBlend,
	};
	inline constexpr std::uint32_t kRasterLightingSpareMask = 7u << kRasterLightingSpareShift;
	static_assert(kRasterHairNormalFlow == 1u << 20 && kRasterRefractionLines == 1u << 20 && kRasterWireframe == 1u << 30 && kRasterLines == 1u << 31,
		"the bits that key families share are not the table's");

	inline constexpr std::uint32_t RasterDecalGroup(std::uint32_t a_flags) { return (a_flags >> kRasterDecalGroupShift) & 3u; }
	inline constexpr std::uint32_t RasterDepthBiasMode(std::uint32_t a_flags) { return (a_flags >> kRasterDepthBiasShift) & 15u; }
	inline constexpr std::uint32_t RasterBlendMode(std::uint32_t a_flags) { return (a_flags >> kRasterBlendModeShift) & 7u; }
	inline constexpr std::uint32_t RasterWriteMode(std::uint32_t a_flags) { return (a_flags >> kRasterWriteModeShift) & 15u; }
	inline constexpr std::uint32_t RasterTerrainGroup(std::uint32_t a_flags) { return (a_flags >> kRasterTerrainGroupShift) & 3u; }
	inline constexpr bool RasterWireframe(std::uint32_t a_flags) { return (a_flags & (kRasterRefraction | kRasterWireframe)) == kRasterWireframe; }
	inline constexpr bool RasterLines(std::uint32_t a_flags) { return (a_flags & (kRasterRefraction | kRasterLines)) == kRasterLines; }
	inline constexpr bool RasterRefractionLines(std::uint32_t a_flags)
	{
		return (a_flags & (kRasterRefraction | kRasterRefractionLines)) == (kRasterRefraction | kRasterRefractionLines);
	}
	inline constexpr std::uint32_t RasterStateBits(std::uint32_t a_flags)
	{
		return a_flags & ~(kRasterTwoSided | kRasterLightingSpareMask | kRasterEffect | kRasterWater | kRasterParticleShader | kRasterSourceAlphaBlend | kRasterDecalNudge |
							 ((a_flags & kRasterRefraction) ? 0u : kRasterWireframe | kRasterLines));
	}
	inline constexpr std::uint32_t RasterLightingSpare(std::uint32_t a_flags) { return (a_flags & kRasterLightingSpareMask) >> kRasterLightingSpareShift; }

	inline constexpr std::uint32_t PackDecalRasterFlags(std::uint32_t a_group, std::uint32_t a_depthBiasMode, std::uint32_t a_blendMode,
		std::uint32_t a_writeMode)
	{
		return ((a_group & 3u) << kRasterDecalGroupShift) | ((a_depthBiasMode & 15u) << kRasterDepthBiasShift) |
		       ((a_blendMode & 7u) << kRasterBlendModeShift) | ((a_writeMode & 15u) << kRasterWriteModeShift);
	}

	inline constexpr std::uint32_t PackTerrainRasterFlags(std::uint32_t a_group, std::uint32_t a_blendMode, std::uint32_t a_writeMode)
	{
		return ((a_group & 3u) << kRasterTerrainGroupShift) | ((a_blendMode & 7u) << kRasterBlendModeShift) | ((a_writeMode & 15u) << kRasterWriteModeShift);
	}

	inline constexpr bool RasterForward(std::uint32_t a_flags) { return (a_flags & kRasterForward) != 0; }
	inline constexpr bool RasterRefraction(std::uint32_t a_flags) { return (a_flags & kRasterRefraction) != 0; }
	/** @brief Every target, as an opaque draw. The blended keys have another mode. */
	inline constexpr std::uint32_t kBlockOutHostWriteMode = 1;
	/** @brief The host of a membrane with a block-out texture, drawn after the texture's holes and before the blended draws. */
	inline constexpr bool RasterBlockOutHost(std::uint32_t a_flags)
	{
		return RasterForward(a_flags) && !RasterRefraction(a_flags) && RasterWriteMode(a_flags) == kBlockOutHostWriteMode;
	}
	inline constexpr std::uint32_t PackRefractionRasterFlags(bool a_falloff, bool a_clamp, bool a_lines)
	{
		return kRasterRefraction | (a_falloff ? kRasterRefractionFalloff : 0u) | (a_clamp ? kRasterRefractionClamp : 0u) |
		       (a_lines ? kRasterRefractionLines : 0u);
	}

	inline constexpr std::uint32_t PackForwardRasterFlags(std::uint32_t a_blendMode, std::uint32_t a_writeMode, bool a_depthTest, bool a_depthWrite)
	{
		return kRasterForward | ((a_blendMode & 7u) << kRasterBlendModeShift) | ((a_writeMode & 15u) << kRasterWriteModeShift) |
		       (a_depthTest ? kRasterForwardDepthTest : 0u) | (a_depthWrite ? kRasterForwardDepthWrite : 0u);
	}

	/** @brief PerGeometry pixel constants. Components the engine does not write for the object hold kUnwrittenBits. */
	struct ObjectShading
	{
		float materialData[4];  // envmap LOD fade, specular LOD fade, alpha
		float emitColor[3];     // emissive colour * emissive multiplier
		float ssrSpecular;      // SSRParams.w: specular LOD fade, 0 when the pass disables it
	};
	static_assert(sizeof(ObjectShading) == 32);

	/** @brief Skylighting's sky map and the precipitation mask, both views of the precipitation accumulator (render mode 0x1C). */
	inline constexpr std::uint32_t kOcclusionViews = 2;
	inline constexpr std::uint32_t kOcclusionSky = 0;
	inline constexpr std::uint32_t kOcclusionPrecipitation = 1;

	/** @brief BSFadeNode's own fields. FadeStateCS runs the node's OnVisible for the main camera. The C++ port is FadeUpdate.h. */
	struct FadeNodeState
	{
		std::uint32_t flags = 0;       // +0xF4, only kFadeFlag* (bits 14, 15, 27)
		float currentFade = 1.0f;      // +0x130
		float snapRadius = 0.0f;       // +0x134: the bound radius at the placement snap (AE 105493)
		std::int32_t lastVisible = 0;  // +0x13C: the fade frame counter it was last in view
		float amountFade = 1.0f;       // +0x140: the last fade driven by fadeAmount
		float metric = 0.0f;           // +0x144: the LOD metric
		float previousMetric = 0.0f;   // +0x148
		float blend = 0.0f;            // +0x14C: the LOD cross-fade
		std::uint32_t levels = 0;      // +0x152 (current and previous level) | +0x153 (LOD type, transition) << 8
		std::uint32_t generation = 0;  // of the static row it was seeded from
		std::uint32_t verdict = 0;     // kFadeVerdict* of its last update
		std::uint32_t frame = 0;       // the scene frame of its last update
	};
	static_assert(sizeof(FadeNodeState) == 48);
	inline constexpr std::uint32_t kFadeFlagFadedIn = 1u << 14;      // fading in
	inline constexpr std::uint32_t kFadeFlagSettled = 1u << 15;      // OnVisible skips the update while fully faded in
	inline constexpr std::uint32_t kFadeFlagLodInUpdate = 1u << 27;  // the update runs the LOD step first
	inline constexpr std::uint32_t kFadeFlagMask = kFadeFlagFadedIn | kFadeFlagSettled | kFadeFlagLodInUpdate;
	// +0x153 (FadeNodeState::levels bits 8-15): the LOD type, and where the cross-fade between two levels stands.
	inline constexpr std::uint32_t kFadeLodTypeMask = 0xFu;
	inline constexpr std::uint32_t kFadeTransitionMask = 0x70u;
	inline constexpr std::uint32_t kFadeTransitionDownNext = 0x00u;  // to a lower level, from the next step on
	inline constexpr std::uint32_t kFadeTransitionDown = 0x10u;      // the blend falls to 0
	inline constexpr std::uint32_t kFadeTransitionSettled = 0x20u;
	inline constexpr std::uint32_t kFadeTransitionUp = 0x30u;         // the blend rises to 1, and the level with it
	inline constexpr std::uint32_t kFadeTransitionUpNext = 0x40u;     // to a higher level, from the next step on
	inline constexpr std::uint32_t kFadeTransitionMoved = 0x80u;      // the last step began or ended a cross-fade
	inline constexpr std::uint32_t kFadeVerdictInView = 1u << 0;      // the bound was in the frustum
	inline constexpr std::uint32_t kFadeVerdictAboveLimit = 1u << 1;  // a tree above the height limit
	inline constexpr std::uint32_t kFadeVerdictServiced = 1u << 2;    // OnVisible ran
	inline constexpr std::uint32_t kFadeVerdictDrawn = 1u << 3;       // it went on into the children
	inline constexpr std::uint32_t kFadeVerdictAnimated = 1u << 4;    // the animation job's update ran first

	struct FadeRootStatic
	{
		FadeNodeState initial;
		float radius = 0.0f;           // +0xF0 at the seed, for lodScale. The root test reads FadeRootBound
		float fadeAmount = 1.0f;       // NiAVObject +0x100
		float nearDistance = 0.0f;     // +0x128
		float farDistance = 0.0f;      // +0x12C
		std::uint32_t pad = 0;         // the shaders' Object, where ~0 means no root. The generation says that
		std::uint32_t bits = 0;        // kFadeRoot*, and +0x109 in bits 8-15
		float lodScale = 1.0f;         // powf(e44, logf(+0xF0 / e40) * e54) with +0x109 bit 1
		std::uint32_t generation = 0;  // new for every listing and reseed, so the state row is seeded again. 0: no root
	};
	static_assert(sizeof(FadeRootStatic) == 80);
	/** @brief The node's world bound, sampled every frame, as BSFadeNode::OnVisible reads it. Valid only with the root row's generation. */
	struct FadeRootBound
	{
		float centre[3] = {};
		float radius = 0.0f;
		std::uint32_t generation = 0;
		std::uint32_t pad[3] = {};
	};
	static_assert(sizeof(FadeRootBound) == 32);
	inline constexpr std::uint32_t kFadeRootPlanMask = 0x3u;            // which OnVisible the node has
	inline constexpr std::uint32_t kFadeRootFade = 0;                   // BSFadeNode's
	inline constexpr std::uint32_t kFadeRootLeaf = 1;                   // BSLeafAnimNode's: the LOD step, then BSFadeNode's
	inline constexpr std::uint32_t kFadeRootTree = 2;                   // BSTreeNode's: the height test, BSLeafAnimNode's, the LOD fix-up
	inline constexpr std::uint32_t kFadeRootOther = 3;                  // another class's: not serviced
	inline constexpr std::uint32_t kFadeRootBitsShift = 8;              // +0x109
	inline constexpr std::uint32_t kFadeRootTreeLod = 1u << 16;         // its LOD switch selects past child 0 (+0x180's +0x12C)
	inline constexpr std::uint32_t kFadeRootTreeThresholds = 1u << 17;  // a type-4 BSTreeNode takes the tree LOD thresholds
	// BSCullingProcess::Process1 (AE 76553) reads them before OnVisible. The first two skip the bound tests.
	inline constexpr std::uint32_t kFadeRootAlwaysDraw = 1u << 20;
	inline constexpr std::uint32_t kFadeRootPreprocessed = 1u << 21;
	inline constexpr std::uint32_t kFadeRootPreprocessHidden = 1u << 22;
	// Under a node the world map hides. The main view skips it while FadeFrame::mapHides is 1.
	inline constexpr std::uint32_t kFadeRootMapHiddenShift = 18;
	inline constexpr std::uint32_t kFadeRootMapHidden = 1u << kFadeRootMapHiddenShift;
	inline constexpr std::uint32_t kNoFadeRoot = ~0u;
	// Which of the slot's two seed rows is current, so a new seed stays off the row the installed tables still read.
	inline constexpr std::uint32_t kFadeRootSeedOdd = 1u << 23;
	// A LOD type (+0x153 & 0xF) stored after the seed was read, as by a disable with a fade. It replaces the state's.
	inline constexpr std::uint32_t kFadeRootTypeShift = 24;
	inline constexpr std::uint32_t kFadeRootTypeMask = 0xFu << kFadeRootTypeShift;
	inline constexpr std::uint32_t kFadeRootTyped = 1u << 28;
	// From the node's seed, and from the coordinator's row.
	inline constexpr std::uint32_t kFadeRootNodeBits = kFadeRootPlanMask | (0xFFu << kFadeRootBitsShift) | kFadeRootTreeThresholds | kFadeRootAlwaysDraw |
	                                                   kFadeRootPreprocessed | kFadeRootPreprocessHidden;
	inline constexpr std::uint32_t kFadeRootCoordinatorBits = kFadeRootTreeLod | kFadeRootMapHidden | kFadeRootSeedOdd |
	                                                          kFadeRootTypeMask | kFadeRootTyped;
	inline constexpr std::size_t FadeSeedRow(std::uint32_t a_slot, std::uint32_t a_bits) { return 2ull * a_slot + ((a_bits & kFadeRootSeedOdd) ? 1u : 0u); }
	/** @brief False without a seed of the row's generation. Must match FadeStateCS.hlsl's MergeSeed. */
	inline bool MergeFadeSeed(const FadeRootStatic& a_root, const FadeRootStatic* a_seeds, std::size_t a_seedCount, std::uint32_t a_slot, FadeRootStatic& a_out)
	{
		const std::size_t at = FadeSeedRow(a_slot, a_root.bits);
		if (!a_seeds || at >= a_seedCount || a_seeds[at].generation != a_root.generation)
			return false;
		// a_out may be a_root.
		FadeRootStatic merged = a_seeds[at];
		merged.generation = a_root.generation;
		merged.fadeAmount = a_root.fadeAmount;
		merged.bits = (a_seeds[at].bits & kFadeRootNodeBits) | (a_root.bits & kFadeRootCoordinatorBits);
		a_out = merged;
		return true;
	}

	/**
	 * @brief A row at fade 1 with neither flag is a node no fade update has reached, and reads as faded out. Must match FadeRows.hlsli's
	 * FadeUnseededState.
	 */
	inline FadeNodeState UnseededFadeState(const FadeRootStatic& a_root)
	{
		FadeNodeState state = a_root.initial;
		if (state.currentFade >= 1.0f && !(state.flags & (kFadeFlagFadedIn | kFadeFlagSettled)))
			state.currentFade = 0.0f;
		return state;
	}

	/** @brief The main camera, and the engine's fade globals by their Address Library ids. */
	struct FadeFrame
	{
		float eye[3]{};                 // the main camera's world position
		float lodAdjust = 0.0f;         // its +0x184. 0 without a camera, which updates nothing
		std::int32_t counter = 0;       // the fade frame counter (AE 390886)
		float deltaTime = 0.0f;         // AE 390954
		std::uint32_t fadesOn = 0;      // OnVisible updates fades (AE 390866)
		std::uint32_t lodUpdates = 0;   // AE 390865
		float fadeInTime = 0.0f;        // AE 390877
		float fadeOutTime = 0.0f;       // AE 390878
		float fadeInAbove = 0.0f;       // AE 390879
		float fadeOutBelow = 0.0f;      // AE 390880
		float blendTime = 0.0f;         // AE 390881
		float distanceMult = 0.0f;      // AE 390884
		float stepMax = 0.0f;           // AE 390885
		float amountTime = 0.0f;        // AE 414542
		float metricScale = 0.0f;       // AE 252903
		float defaultScale = 0.0f;      // AE 470010
		float metricOverride = 0.0f;    // AE 414551
		std::uint32_t overridden = 0;   // kFadeSpecialA differs from kFadeSpecialB. When clear it also selects OnVisible's type-6 branch
		float lodFar = 0.0f;            // AE 414546
		float lodNear = 0.0f;           // AE 414553
		float treeLodFar = 0.0f;        // AE 414547
		float treeLodNear = 0.0f;       // AE 414554
		float lodMinimum = 0.0f;        // AE 415263
		float one = 1.0f;               // AE 186482
		float amountSnapAbove = 0.0f;   // AE 196368
		float amountSnapOffset = 0.0f;  // AE 186632
		float snapRadiusLimit = 0.0f;   // AE 470092
		float treeHeightBase = 0.0f;    // BSTreeNode::OnVisible's height test: AE 414568
		float treeHeightLimit = 0.0f;   // AE 390927, +infinity while the test is off
		// The game updates this render stands for, at least 1. The counter rises once in each.
		std::uint32_t updates = 1;
		float divisors[16]{};  // AE 390867, per LOD type
		// Per frame, since the invocation is prepared ahead of the commit. outSlot is the published states this render writes
		// (FrameView::RenderSerial's parity). carryIndex is the SRV of the last published states while the step states are a version
		// FadeStateCS has not stepped, as after a growth, else 0.
		std::uint32_t rootCount = 0, sceneFrame = 0, outSlot = 0, carryIndex = 0;
		// For the animation job's fade update (AE 19384) on a root its last cull missed.
		float animEye[3]{};
		float animLodAdjust = 0.0f;
		std::int32_t animCounter = 0;
		float animDeltaTime = 0.0f;
		float animStepMax = 0.0f;    // for one update, since the job steps one at a time
		std::uint32_t mapHides = 0;  // FrameView::MapHidesWorld
	};
	// Per root, the scene frame of the batch that updated it and how many times. The job can update a node more than once between culls.
	inline constexpr std::uint32_t kFadeAnimatedCountBits = 4;
	inline constexpr std::uint32_t kFadeAnimatedCountMask = (1u << kFadeAnimatedCountBits) - 1;
	inline constexpr std::uint32_t FadeAnimatedWord(std::uint32_t a_frame, std::uint32_t a_count)
	{
		return (a_frame << kFadeAnimatedCountBits) | (a_count < kFadeAnimatedCountMask ? a_count : kFadeAnimatedCountMask);
	}
	static_assert(sizeof(FadeFrame) == 240);

	/**
	 * @brief One indirect draw in the command signature's argument order, 4-byte aligned as BasicRHI packs arguments.
	 *
	 * Rows and blocks are device addresses. The vertex buffers are view refs, since only vertex stages read them: no DCLF pipeline has input
	 * assembly, and no draw reads the views' sizes.
	 */
#pragma pack(push, 4)
	struct DrawSequence
	{
		std::uint32_t pipelineIndex;  // a template's pipeline table index. BuildDraws writes 0
		// The next 18 words are one Constant argument, the per-draw push data, in the order of DCLFObjects.hlsli's DCLFPushData.
		std::uint64_t pipelineRowAddress;
		std::uint64_t materialRowAddress;
		std::uint32_t objectIndex;
		RenderGraph::BufferRef vertexBufferRef;  // null without the render graph
		std::uint32_t vertexBufferSize;          // no draw reads it
		std::uint32_t vertexStride;
		RenderGraph::BufferRef streamBufferRef;  // slot 1: a face shape's positions, else the slot 0 view again
		std::uint32_t streamBufferSize;          // no draw reads it
		std::uint32_t streamStride;
		std::uint32_t blockPad;            // 0. BasicRHI aligns pushed addresses to 8 bytes
		std::uint64_t permutationAddress;  // b4, both stages: pipeline row + kPipelineRowPermutation
		std::uint64_t psMaterialAddress;   // PS b1: material row + kMaterialRowPS
		std::uint64_t indexBufferAddress;  // GeometryBuffers::indexAddress
		std::uint32_t indexBufferSize;
		std::uint32_t indexFormat;  // DXGI_FORMAT_R16_UINT
		std::uint32_t indexCount;
		std::uint32_t instanceCount;
		std::uint32_t firstIndex;
		std::int32_t vertexOffset;
		std::uint32_t firstInstance;
	};
#pragma pack(pop)
	static_assert(sizeof(DrawSequence) == 112);
	static_assert(offsetof(DrawSequence, pipelineRowAddress) == 4);
	static_assert(offsetof(DrawSequence, materialRowAddress) == 12);
	static_assert(offsetof(DrawSequence, objectIndex) == 20);
	static_assert(offsetof(DrawSequence, vertexBufferRef) == 24);
	static_assert(offsetof(DrawSequence, streamBufferRef) == 40);
	static_assert(offsetof(DrawSequence, blockPad) == 56);
	static_assert(offsetof(DrawSequence, permutationAddress) == 60);
	static_assert(offsetof(DrawSequence, psMaterialAddress) == 68);
	static_assert(offsetof(DrawSequence, indexBufferAddress) == 76);
	static_assert(offsetof(DrawSequence, indexCount) == 92 && offsetof(DrawSequence, firstIndex) == 100);
	static_assert(offsetof(DrawSequence, instanceCount) == 96 && offsetof(DrawSequence, vertexOffset) == 104 && offsetof(DrawSequence, firstInstance) == 108);
}
