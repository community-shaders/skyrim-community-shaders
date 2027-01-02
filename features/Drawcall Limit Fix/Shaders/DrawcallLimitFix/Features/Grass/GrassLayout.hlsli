#ifndef DCLF_GRASS_LAYOUT_HLSLI
#define DCLF_GRASS_LAYOUT_HLSLI

// Grass's GPU rows, flags and limits, for the shaders and C++. GrassLayout.h includes this file inside DCLF::GrassInstances, so each is declared
// once (SceneRenderer/SharedLayout.hlsli).
// An offset is here only for a field that a shader picks by an index, since a load of the whole row would read every element. GrassLayout.h
// checks them.

#ifdef __cplusplus
using uint = std::uint32_t;
using GrassShared::WindConstants;
#else
#	include "Common/GrassWindLayout.hlsli"
#	include "SceneRenderer/SharedLayout.hlsli"
#endif

// Tier 0 is the full mesh. Tiers 1 and 2 are Grass Optimizations' _LOD0 and _LOD1 meshes.
static const uint kTiers = 3;
static const uint kMaxBuckets = 1024;
// A draw slot is bucket * 3 + tier.
static const uint kMaxDrawSlots = kTiers * kMaxBuckets;
static const uint kNoIndices = 0xFFFFFFFFu;
static const uint kNoMesh = 0xFFFFFFFFu;

// The engine's instance record (GrassLayout.h).
static const uint kInstanceBytes = 32;

struct ShapeRow
{
	SHARED_FLOAT3(origin, 0.0f);  // the shape's world translation at capture
	uint bucket SHARED_DEFAULT(0);
	// The instances it owns. An owner word that names the shape for another instance is out of date.
	uint firstInstance SHARED_DEFAULT(0);
	uint count SHARED_DEFAULT(0);           // 0 when free or not uploaded
	float spawnStart SHARED_DEFAULT(0.0f);  // the fade clock when the shape arrived
	uint flags SHARED_DEFAULT(0);
};

/** @brief GrassIndicesCS copies indexCount indices from indexRef to firstIndex in the index arena every frame, with the leads behind them. */
struct MeshRow
{
	SHARED_BUFFER(vertexRef);
	SHARED_BUFFER(indexRef);
	SHARED_ADDRESS(vertexDesc, 0);  // the engine's vertex descriptor
	uint indexCount SHARED_DEFAULT(0);
	uint vertexStride SHARED_DEFAULT(0);
	uint firstIndex SHARED_DEFAULT(kNoIndices);  // in the index arena, even
	uint vertexCount SHARED_DEFAULT(0);
	uint pad[2] SHARED_DEFAULTS();
};

static const uint kBucketTruePbr = 1u << 0;  // drawn by the second colour program
static const uint kBucketSphereNormal = 1u << 1;
static const uint kBucketTierOne = 1u << 2;
static const uint kBucketTierTwo = 1u << 3;
static const uint kBucketWindStill = 1u << 4;   // GrassWindClass::kStill
static const uint kBucketUnderwater = 1u << 5;  // the engine's wave, without the grass wind
// Shifted by the tier: its sway is capped by height, so its base stays planted (GrassMeshLibrary::NeedsBasePin).
static const uint kBucketPinBase = 1u << 6;
static const uint kBucketPinBaseMask = ((1u << kTiers) - 1) * kBucketPinBase;
// Shifted by the tier: it has a diffuse of its own but not the maps the material's shading reads, so it always gets simple shading.
static const uint kBucketNoMaps = 1u << 9;
// The high 16 bits: what the bucket adds to the epochs of its streaming feedback (TextureFeedback::TenancyOf).
static const uint kBucketTenancyShift = 16;

struct BucketRow
{
	uint mesh[kTiers] SHARED_DEFAULTS(kNoMesh, kNoMesh, kNoMesh);
	uint flags SHARED_DEFAULT(0);
	// Tiers 0 and 1 fill upward from their base. Tier 2 shares tier 1's range and fills downward from its end.
	uint visibleBase[kTiers] SHARED_DEFAULTS();
	uint instanceCount SHARED_DEFAULT(0);  // each visible range's capacity. 0 for a free or not yet drawable slot
	SHARED_DESCRIPTOR(pbrSampler);
	SHARED_DESCRIPTOR(depthSampler);
	SHARED_DESCRIPTOR(colourSampler);
	float alphaRef SHARED_DEFAULT(0.0f);
	SHARED_FLOAT3(boundCenter, 0.0f);
	float modelRadius SHARED_DEFAULT(0.0f);
	float wavePeriod SHARED_DEFAULT(0.0f);
	// Tier 0's mesh cost bias: 1/sqrt(cost) and sqrt(cost).
	float distScale SHARED_DEFAULT(1.0f);
	float minPixelScale SHARED_DEFAULT(1.0f);
	uint pbrFlags SHARED_DEFAULT(0);
	SHARED_FLOAT3(scaleMask, 0.0f);
	float occlusionRadius SHARED_DEFAULT(0.0f);                    // the canopy sphere's radius, the largest of the drawn tiers'
	float canopyHeight[kTiers] SHARED_DEFAULTS(1.0f, 1.0f, 1.0f);  // model-space height per tier. Negative marks a flat mesh
	float fuzzRoughness SHARED_DEFAULT(-1.0f);                     // TruePBR's PBRParams5.x: negative uses the base roughness
	SHARED_FLOAT4(pbrParams1, 0.0f);                               // roughness scale, specular level, emissive scale, displacement scale (0 without a displacement map)
	SHARED_FLOAT4(pbrParams2, 0.0f);                               // subsurface colour rgb, opacity
	SHARED_FLOAT2(windDirection, 0.0f, 1.0f);                      // WindVector.xy, the shapes' model Y axis in world space
	SHARED_FLOAT2(lodMeshCost, 1.0f, 1.0f);                        // sqrt(cost) of tiers 1 and 2
	SHARED_FLOAT4(pbrParams3, 0.0f);                               // fuzz colour rgb, weight
	SHARED_FLOAT4(pbrParams4, 0.0f);                               // subsurface balance, front and back specular weights, back roughness scale
};
static const uint kBucketMesh = 0;
static const uint kBucketVisibleBase = 16;
static const uint kBucketCanopyHeight = 96;

// PackLayoutTexel's of a black texel, which is never complex grass's. True PBR grass has it whatever its diffuse holds.
static const uint kPlainLayoutTexel = 1u << 31;

/** @brief The maps are True PBR grass's. */
struct TextureRow
{
	SHARED_DESCRIPTOR(diffuseIndex);
	uint layoutTexel SHARED_DEFAULT(0);  // PackLayoutTexel's, or 0: the shader reads the texel itself
	SHARED_DESCRIPTOR(normalIndex);
	SHARED_DESCRIPTOR(rmaosIndex);
	SHARED_DESCRIPTOR(featuresIndex);
	SHARED_DESCRIPTOR(fuzzIndex);
	SHARED_DESCRIPTOR(emissiveIndex);
	SHARED_DESCRIPTOR(displacementIndex);
};

/** @brief The rows are uploaded one by one, each with the owners of the descriptors it names. */
struct BucketEntry
{
	BucketRow row;
	TextureRow textures[kTiers];
};
static const uint kBucketTextures = 192;

// In fadeFlags' high 16 bits.
static const uint kFrameTierMask = 3u;
static const uint kFrameCollision = 1u << 2;
static const uint kFrameSimpleShading = 1u << 3;

/** @brief Written by the cull for the vertex stage. Packed tight because large lists have millions of instances. */
struct InstanceFrame
{
	uint wind SHARED_DEFAULT(0);       // halfs: wind at this frame's timer (low) and the previous frame's (high)
	uint fadeFlags SHARED_DEFAULT(0);  // fade as unorm16 (low), flags (high)
	uint light SHARED_DEFAULT(0);      // the instance's place in the light table, when that has room
};
static const uint kFrameLight = 8;

/**
 * @brief The light all pixels of a visible instance share. The light table holds the slots of kLitInstances visible instances, then their
 * light. The resolve lights an instance past them per pixel, so a scene with more only costs more.
 */
struct InstanceLight
{
	SHARED_FLOAT3(sunAttenuation, 0.0f);
	float sunVisibility SHARED_DEFAULT(0.0f);
	SHARED_FLOAT4(skylighting, 0.0f);  // SH
};
static const uint kLitInstances = 65536;

static const uint kCullMidLod = 1u << 0;
static const uint kCullFarLod = 1u << 1;
static const uint kCullOcclusion = 1u << 2;  // test the HZB

/** @brief Grass Optimizations' settings, as the cull takes them. */
struct CullRow
{
	float edgeFadeFraction SHARED_DEFAULT(0.0f);
	float fullDetailPx SHARED_DEFAULT(0.0f);
	float minKeep SHARED_DEFAULT(1.0f);
	float fadeBand SHARED_DEFAULT(0.15f);
	float costBias SHARED_DEFAULT(0.0f);
	float costBiasStart SHARED_DEFAULT(0.0f);
	float projScale SHARED_DEFAULT(0.0f);
	float maxDistSq SHARED_DEFAULT(0.0f);
	float alphaParam1 SHARED_DEFAULT(0.0f);
	float alphaParam2 SHARED_DEFAULT(0.0f);
	float invisibleFadeCull SHARED_DEFAULT(0.0f);
	float simpleShadingPx SHARED_DEFAULT(0.0f);
	float collisionDistSq SHARED_DEFAULT(0.0f);
	float midLodPx SHARED_DEFAULT(0.0f);
	float farLodPx SHARED_DEFAULT(0.0f);
	float lodBandPx SHARED_DEFAULT(0.0f);
	uint flags SHARED_DEFAULT(0);
	float occlusionDepthBias SHARED_DEFAULT(0.0f);  // separation behind an occluder, as a fraction of its view depth
	float occlusionTightness SHARED_DEFAULT(1.0f);  // scales the occlusion sphere; below 1 culls more
};

/** @brief GrassShared::WindFrame, which the cull applies to each instance's wave. */
struct WindRow
{
	WindConstants constants SHARED_DEFAULTS();
	SHARED_FLOAT2(stormTime, 0.0f);  // extra wave time, now and the previous frame's
	uint enabled SHARED_DEFAULT(0);
	float engineStrength SHARED_DEFAULT(0.0f);  // the sway without the grass wind's scale, for underwater grass
};

/** @brief The frame's one row. Holds the engine's grass constants from SetupGeometry's b2. */
struct DrawRow
{
	SHARED_BUFFER(instances);
	SHARED_BUFFER(shapes);
	SHARED_BUFFER(buckets);
	SHARED_BUFFER(meshes);
	SHARED_BUFFER(owners);
	SHARED_BUFFER(frame);
	SHARED_BUFFER(visible);
	uint instanceSlots SHARED_DEFAULT(0);  // 0 means grass draws nothing this frame
	uint shapeSlots SHARED_DEFAULT(0);
	SHARED_FLOAT4(windVector, 0.0f);  // z is the strength. xy come from each bucket unless w is 1
	float timeBase SHARED_DEFAULT(0.0f);
	float prevTimeBase SHARED_DEFAULT(0.0f);
	float fadeNow SHARED_DEFAULT(0.0f);
	float fadeInTimeRcp SHARED_DEFAULT(0.0f);  // 0 without a spawn fade
	SHARED_FLOAT4(dirLightDirection, 0.0f);    // w: ShadowClampValue
	SHARED_FLOAT4(dirLightColor, 0.0f);        // w: FogNearColor.w
	SHARED_FLOAT4(ambientColor, 0.0f);
	SHARED_DESCRIPTOR(shadowMaskIndex);
	SHARED_DESCRIPTOR(collisionIndex, DescriptorIndex::Sentinel(~0u));  // ~0u means no displacement
	uint bucketSlots SHARED_DEFAULT(0);
	SHARED_DESCRIPTOR(collisionMaskIndex, DescriptorIndex::Sentinel(~0u));  // ~0u counts every tile as active
	// Where the displacement texture lies (GrassShared::CollisionConstants).
	SHARED_FLOAT2(collisionOffset, 0.0f);
	SHARED_UINT2(collisionOrigin, 0);
	SHARED_DESCRIPTOR(wrapSampler);            // Skylighting's probe volume
	float emissiveScale SHARED_DEFAULT(1.0f);  // times each True PBR bucket's own (SceneRenderer::EmissiveUnits)
	SHARED_BUFFER(light);
	SHARED_BUFFER(feedback);  // TextureFeedback::Ref, or null
	SHARED_BUFFER(indexArena);
	uint meshSlots SHARED_DEFAULT(0);  // the mesh rows that were sent. Later ones can hold undefined memory
	CullRow cull;
	WindRow wind;
};
static const uint kRowGustTable = 320;

/**
 * @brief The draws buffer's start. ExecuteIndirect takes the phases' draw counts. A colour program's resolve draws nothing at 0 colourDraws.
 */
struct DrawsHeader
{
	uint phaseOneDraws SHARED_DEFAULT(0);
	uint phaseTwoDraws SHARED_DEFAULT(0);
	uint colourDraws[2] SHARED_DEFAULTS();
	uint retests SHARED_DEFAULT(0);
	uint phaseOneInstances SHARED_DEFAULT(0);
	uint phaseTwoInstances SHARED_DEFAULT(0);
	uint pad SHARED_DEFAULT(0);
};
// The words that the shaders count in.
static const uint kPhaseOneDraws = 0;
static const uint kPhaseTwoDraws = 4;
static const uint kColourDraws = 8;
static const uint kRetests = 16;
static const uint kPhaseOneInstances = 20;
static const uint kPhaseTwoInstances = 24;

/**
 * @brief The instance word, then DrawIndexedInstanced arguments. D3D12 below Shader Model 6.8 writes the word into a push constant. Vulkan
 * skips it (FamilyPipelines::argumentsOffset).
 * vertexOffset is the draw slot << 16. The indices are R16, so on Vulkan, whose SV_VertexID adds the vertex offset, the vertex stage splits
 * the two. On D3D12 RunGrass.hlsl reads the slot from SV_StartVertexLocation, or below SM 6.8 takes the instance's own bucket and tier.
 */
struct DrawArgs
{
	uint instanceWord SHARED_DEFAULT(0);
	uint indexCount SHARED_DEFAULT(0);
	uint instanceCount SHARED_DEFAULT(0);
	uint firstIndex SHARED_DEFAULT(0);
	int vertexOffset SHARED_DEFAULT(0);
	uint firstInstance SHARED_DEFAULT(0);
};

// After the draws buffer's header come two count arrays, then a DrawArgs array per depth phase.
static const uint kCountsOffset = sizeof(DrawsHeader);
static const uint kPhaseOneCountsOffset = kCountsOffset + kMaxDrawSlots * 4;
static const uint kPhaseOneArgs = kPhaseOneCountsOffset + kMaxDrawSlots * 4;
static const uint kPhaseTwoArgs = kPhaseOneArgs + kMaxDrawSlots * sizeof(DrawArgs);
static const uint kDrawsBytes = kPhaseTwoArgs + kMaxDrawSlots * sizeof(DrawArgs);

#endif  // DCLF_GRASS_LAYOUT_HLSLI
