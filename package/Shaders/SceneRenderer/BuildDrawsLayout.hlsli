#ifndef DCLF_BUILD_DRAWS_LAYOUT_HLSLI
#define DCLF_BUILD_DRAWS_LAYOUT_HLSLI

// What the scene's culling shares between C++ and the shaders: its inputs, its per-frame values, its counters and its flags. GpuLayouts.h
// includes this file inside SceneRenderer::Draws, so each is declared once (SharedLayout.hlsli).

#ifdef __cplusplus
using uint = std::uint32_t;
#else
#	include "SceneRenderer/SharedLayout.hlsli"
#	define faceCount rootProgramsIndex
#	define faceBucketStride memberQueriesIndex
#	define foliageNumbersIndex memberQueriesIndex
#endif

/** @brief The view bits an input takes part in, and the key each kind of view draws it by. */
struct DrawViewWords
{
	uint mask SHARED_DEFAULT(0);
	uint shadowKey SHARED_DEFAULT(~0u);              // caster key slot, shared by every caster mode
	uint occlusionKey[2] SHARED_DEFAULTS(~0u, ~0u);  // each occlusion map's key slot
};

/** @brief One object's row in the list that every view's culling reads. */
struct DrawInput
{
	uint pipelineIndex;  // main set index, or a shadow input's key slot
	uint recordIndex;    // its rows (GpuLayouts.h, RowsOf)
	uint geometryIndex;  // GeometryDraw
	uint flags;          // object flags, plus kInputDrawable for this epoch
	DrawViewWords view;
	// Lets the colour segment find the visibility the depth segment published.
	uint objectIndex;
	uint decalOrdinal;  // a decal's slot in its group's range
	uint ranges;        // what it draws of its geometry (Records.h's kRangeChain and kRangeLod bits)
	// A face shape's second vertex stream: the GeometryDraw holding its row, or ~0u.
	uint streamIndex SHARED_DEFAULT(~0u);
	// Fade root slot or ~0u. Depth phase 1 drops the input while OnVisible stops its root, shadow views while it fades.
	uint fadeRoot SHARED_DEFAULT(~0u);
	uint shadowRow SHARED_DEFAULT(0);           // a caster's ShadowMaterialRow
	uint sunCasterExclusion SHARED_DEFAULT(0);  // a caster's feature bits that drop it from a sun view that excludes them
	float fadeDistance SHARED_DEFAULT(0.0f);
};

/** @brief One vertex and index range that a draw can take. */
struct GeometryDraw
{
	SHARED_BUFFER(vertexBufferRef);  // pulled by the vertex stages
	uint vertexBufferSize;
	uint vertexStride;
	SHARED_ADDRESS(indexBufferAddress);  // device address
	uint indexBufferSize;
	uint indexCount;
	uint firstIndex;
	uint nextRange;         // GeometryBuffers::nextRange
	SHARED_UINT2(lodEnds);  // GeometryBuffers::lodEnds
};

// Values fixed for a pass. Per-execution ones live in BuildDrawsLatch, so the recorded dispatch never changes.
struct BuildDrawsConstants
{
	uint latchIndex;      // the latch block's SRV
	uint sequencesIndex;  // DrawSequence rows. ShadowViews: the views' table (ShadowBuildView)
	uint countIndex;      // the counter words. ShadowViews: the table's rows
	// Row strides, for the slots packed as RowsOf does.
	uint materialRowStride;
	uint phaseBits;        // the culling phase in bits 4-7. The latch has the other cullFlags
	uint visibilityIndex;  // RWByteAddressBuffer: one uint per object in the tables. The single phase does not use it
	uint latchOffset;      // this dispatch's BuildDrawsLatch, bytes into the latch block. ShadowViews: the frame slot's region
	uint frustumIndex;     // per object, the last frame it was in the frustum (depth phase 1 only)
	uint hzbIndex;         // 0 when there is no HZB to test against
	uint hzbSizePacked;    // mip 0: width in the low 16 bits, height in the high 16
	uint hzbMips;
	uint casterRowCapacity;  // ShadowCasterRows only
	uint decalStride;        // colour segment: the ordinals a decal group has room for
	uint pipelineRowStride;
	// FadeStateCS's roots. Depth phase 1 and shadow views only.
	uint fadeRootsIndex;
	// Each object's strict-light gate. Shadow views and the colour segment.
	uint objectGatesIndex;
	// Shadow views and the depth phases.
	uint bucketCountsIndex;
	// Each geometry's first index in the index pool. Shadow views and the depth segment.
	uint poolFirstsIndex;
	SHARED_ALIASES(uint rootProgramsIndex, uint faceCount);  // PreparePortalQueries: each root's program. ViewFaces: the set's faces
	// Depth phases: the pose groups the posed foliage vertices have room for. The raster draws take an object past them.
	uint foliagePoseGroups;
	// Colour segment only.
	uint plainCountsIndex;
	// PreparePortalQueries writes the queries. ViewFaces: each face's bucket count words. The main view's culls: the foliage numbers.
	SHARED_ALIASES3(uint memberQueriesIndex SHARED_DEFAULT(0), uint faceBucketStride, uint foliageNumbersIndex);
	uint memberResultsIndex SHARED_DEFAULT(0);
	uint foliageRecordsIndex SHARED_DEFAULT(0);
	// The depth phases' retest list. Phase 1 grows phase 2's indirect dispatch by a group per 64 entries. With none, phase 2 runs over
	// every input.
	uint retestsIndex SHARED_DEFAULT(0);
	uint retestDispatchIndex SHARED_DEFAULT(0);
};

/** @brief One BuildDrawsCS dispatch's values for one execution, written into a latch block by the render thread. */
struct BuildDrawsLatch
{
	uint dispatch[3];       // groups x, y, z
	uint drawCount;         // inputs to cull
	uint cullFlags;         // mode in bits 0-3, NoNearPlane at bit 9
	uint visibilityStamp;   // marks the verdicts as this frame's
	uint hzbUvScalePacked;  // rendered area over the area the HZB covers, 16-bit fixed point
	uint cullPlaneMask;     // which of cullPlanes are tested; 0 for the main camera
	// Row-major for mul(M, v). Camera-relative, so a reader subtracts cullEye from a world position first.
	SHARED_MATRIX(viewProj);
	// A shadow view's caster volume in world space (NiCullingProcess::customCullPlanes). Inside is where dot(normal, p) - constant >= 0.
	SHARED_FLOAT4_ARRAY(cullPlanes, 6);
	// A shadow view's pipeline map row, bytes into the latch block. 0 for the main camera.
	uint pipelineMapOffset;
	// With kSunTestOn the colour pass tests kObjectSunTest inputs against the cascades.
	uint sunState;
	// BSTreeNode::OnVisible's height test (base, limit). +infinity turns it off.
	SHARED_FLOAT2(treeHeight);
	// The camera position and LOD factor (NiCamera +0x184), for BSFadeNode::OnVisible's distance.
	SHARED_FLOAT4(fadeEye);
	// The sun cascades, bytes into the latch block.
	uint sunCascadeOffset;
	// A sun view's full-frustum processes. An input whose entry sphere is outside all of them is no sun caster. 0 skips the test.
	uint sunEntryOffset;
	// The colour pass's local shadow lights, for each input's Light Limit Fix shadow mask.
	uint localShadowOffset;
	// A shadow view's bucket table.
	uint bucketTableOffset;
	// FadeStateCS's states from the frame before.
	uint fadeStatesIndex;
	uint phaseTwoBucketTableOffset;
	// Each pipeline slot's Z-prepass bucket, or each LOD slot's for a reflection face.
	uint bucketMapOffset;
	uint placementsIndex;
	// The installed payload's. Shadow and occlusion views get the shadow rows.
	uint inputsIndex;
	uint geometriesIndex;
	// An input with none of these view types is skipped. 0 skips the test.
	uint viewBits;
	// A focus view's target fade root slot + 1. 0 skips the test.
	uint focusRoot;
	uint materialRowsLo, materialRowsHi, pipelineRowsLo, pipelineRowsHi;
	// Fade seeds hold a root's values until its first FadeStateCS update.
	uint fadeSeedsIndex;
	// The colour segment's bucket map, bytes into the latch block. With 0 every colour draw counts as unplanned.
	uint plainMapOffset;
	// The depth segment's main-camera portal programs, 0 for none.
	uint portalProgramsIndex;
	uint strictGatesIndex;
	// Terrain Blending's eye, with the near distance in w. Terrain group 1 draws within it go to the twin bucket. w = 0 is off.
	SHARED_FLOAT4(terrainNear);
	// Strict-light gating: the light's place in the words at strictGatesIndex + 1, or 0.
	uint strictContext;
	// Each shadow key slot's vertex layout, copied into the sequence so one bucket can draw every layout.
	uint slotLayoutsOffset;
	// Depth phase 1: the camera that drew the depth pyramid (GpuPyramidCamera), bytes into the latch block, or 0 for an empty pyramid.
	uint pyramidCameraOffset SHARED_DEFAULT(0);
	// The fade root bounds pool's backing, which FadeStateCS reads. 0 for none.
	uint fadeRootBoundsIndex;
	// The frame's per-object rows from the feature pass that owns them. Null for none.
	SHARED_BUFFER(frameRowsRef);
	uint frameRowsCount;
	// Depth segment: the stamp of the last render whose main camera stamped before this one. Often not visibilityStamp - 1, since the
	// game half counts too. ~0u matches none.
	uint previousVisibilityStamp SHARED_DEFAULT(~0u);
	// The eye viewProj is relative to, which fadeEye may not be. w holds the CullPlaneMargin.
	SHARED_FLOAT4(cullEye);
	// A sun view drops each input whose DrawInput::sunCasterExclusion meets these (ShadowViewSet::excludedFeatureBits), such as Interior
	// Sun's panes while their window entries are drawn. 0 for other views.
	uint viewExcludedFeatureBits SHARED_DEFAULT(0);
	uint unusedWord SHARED_DEFAULT(0);
	SHARED_UINT2(unused);
};
struct GpuPyramidCamera
{
	SHARED_MATRIX(viewProj);  // row-major and relative to eye, as BuildDrawsLatch::viewProj
	SHARED_FLOAT3(eye);
	float pad SHARED_DEFAULT(0.0f);
};
// A focus target that is not a listed root, so no input matches.
static const uint kFocusRootNone = 0xFFFFFFFFu;
// BuildDrawsLatch::cullFlags: the mode in bits 0-3 (0 off, 1 frustum, 2 frustum then HZB), the phase in bits 4-7, and these.
// The world map hides the world: inputs with kObjectMapHidden draw nothing in any view.
static const uint kCullMapHidesShift = 24;
static const uint kCullMapHides = 1u << kCullMapHidesShift;
// A clamped view (0xE) pancakes casters in front of its near plane onto it, so the near plane rejects nothing.
static const uint kCullNoNearPlane = 0x200;
static const uint kCullSunEntry = 0x1000;
// Skylighting's occlusion size test: a bound radius <= 32 draws nothing.
static const uint kCullMinRadius = 0x2000;
// Occlusion maps drop occluders under a fade root that OnVisible stops at, as Precipitation::SetupMask culls. Set while the engine's
// fades are on (AE 390866).
static const uint kCullFadeOnVisible = 0x4000;
// A point light hemisphere (BSParabolicCullingProcess), tested against the light's sphere and plane. AE 108609's codes (ParabolicSphereMask).
static const uint kCullParabolic = 0x80000;
static const uint kCullParabolicBack = 0x100000;
static const uint kCullParabolicBothSides = 0x200000;
// Which key word a view reads, in bits 16-17. 0 is the pipeline word, 1 shadowKey, 2 and 3 occlusionKey[0] and [1].
static const uint kCullKeyShift = 16;

static const uint kSunTestOn = 1u << 31;

/** @brief One view's row in the table BuildDrawsCS's ShadowViews dispatch reads. */
struct ShadowBuildView
{
	uint latchAt SHARED_DEFAULT(0);        // the view slot's BuildDrawsLatch, bytes into the frame slot's region
	uint drawArgsIndex SHARED_DEFAULT(0);  // draw arguments, count words and bucket counts (UAVs)
	uint countIndex SHARED_DEFAULT(0);
	uint bucketCountsIndex SHARED_DEFAULT(0);
	uint casterRowsIndex SHARED_DEFAULT(0);  // shared caster rows (UAV), then each object's first row (SRV)
	uint casterFirstsIndex SHARED_DEFAULT(0);
};

/** @brief The planes of one full-frustum sun cull. The renderer fits one for the sun (SunViews.cpp). */
struct SunEntryProcess
{
	uint mask SHARED_DEFAULT(0);  // the active planes
	uint pad[3] SHARED_DEFAULTS();
	SHARED_FLOAT4_ARRAY(planes, 6)
	SHARED_DEFAULTS();  // (normal, constant), inside where dot(normal, p) - constant >= 0
#ifdef __cplusplus
	bool operator==(const SunEntryProcess&) const = default;
#endif
};
/** @brief One sun cascade: plane masks (custom 0: none), 6 planes and 6 custom planes. */
struct GpuCascade
{
	uint masks[2] SHARED_DEFAULTS();
	uint pad[2] SHARED_DEFAULTS();
	SHARED_FLOAT4_ARRAY(planes, 12)
	SHARED_DEFAULTS();
};
static const uint kSunRegionHeader = 16;

/** @brief One cull volume of a local shadow light. A light with several shadowmap descriptors has one each, with the same mask bit. */
struct GpuShadowVolume
{
	uint masks[2];                    // the active planes: frustum (planes 0-5), custom (6-11)
	uint maskBit;                     // Light Limit Fix's ShadowBitMask bit (1 << maskIndex)
	uint affectsLand;                 // 1 when landscape takes this light too
	SHARED_FLOAT4(sphere);            // the light's centre and radius
	SHARED_FLOAT4_ARRAY(planes, 12);  // (normal, constant), inside where dot(normal, p) - constant >= 0
	// A portal-strict point light's atlas entry + 1. 0 means not gated.
	uint portalContext;
	uint padding[3];
};

// The depth segment culls every candidate but records only inputs with a bindings record.
static const uint kInputDrawable = 1u << 16;
// The visibility word per object: the verdict in bits 0-1, whether the depth phases and the colour segment drew it, and the
// stamp of the frame that wrote it.
static const uint kVisibilityOccludedRetest = 0, kVisibilityVisible = 1, kVisibilityRejectedFinal = 2, kVisibilityUnpublished = 3;
static const uint kVisibilityVerdictMask = 3;
static const uint kVisibilityDepthDrawn = 1u << 2;
static const uint kVisibilityColourDrawn = 1u << 3;
static const uint kVisibilityStampShift = 4;
// Its frustum word: the stamp of the last frame the bound was in view, and whether its root's fade hid it then.
static const uint kFrustumStampMask = 0x0FFFFFFFu;
static const uint kFrustumFadeHidden = 1u << 31;
// The views an object takes part in.
static const uint kViewMainCull = 1u << 0;     // main-camera visibility candidate, the depth segment's inputs
static const uint kViewMain = 1u << 1;         // drawn by the main camera
static const uint kViewSunCaster = 1u << 2;    // the sun's cascades
static const uint kViewSpotCaster = 1u << 3;   // the other clamped views (spot lights)
static const uint kViewPointCaster = 1u << 4;  // the point lights' paraboloids
// Bits 5 and 6 are the occlusion maps' (sky and precipitation). Bit 7 is the water reflection's.
static const uint kViewDecal = 1u << 8;        // a decal: the colour segment's decal buckets only
static const uint kViewForward = 1u << 9;      // a forward object, which the CPU pipeline draws
static const uint kViewRefraction = 1u << 10;  // kRasterRefraction, drawn by the forward epoch's refraction pass
// Bit 11 is First Person's.
// An object of a deferred range family (water). The colour segment culls it into its deferred ranges, which a later epoch draws. Never a
// depth segment input, so it never writes the HZB.
static const uint kViewWater = 1u << 12;

// Marks a terrain group 1 bucket whose twin, the next bucket, takes the slot's near blocks.
static const uint kBucketTerrainPair = 1u << 31;

// The header of the bucket map that routes each colour draw.
static const uint kPlainMapHeaderWords = 8;

// The counter words, zeroed before the dispatches that count in them.
static const uint kCountWords = 48;
// The colour segment's: sequences written, and draws dropped, which must stay 0. A main or decal draw is dropped when its set index has
// no bucket or the bucket is full, a deferred one for either reason in one word.
static const uint kCountDrawnWord = 0;
static const uint kCountUnplannedWord = 1;
static const uint kCountBucketOverflowWord = 2;
static const uint kCountDeferredDroppedWord = 3;
static const uint kColourCountWords = 4;
// The depth phases': rejected by the frustum, the portals or a room gate, tested at all, and rejected by the HZB.
static const uint kCountCulledWord = 4;
static const uint kCountTestedWord = 5;
static const uint kCountOccludedWord = 6;
static const uint kCountDrawnPhaseTwoWord = 7;
// Length of depth phase 1's retest list, where phase 2's threads stop.
static const uint kCountRetestsWord = 8;
// Phase 1's inputs under a fade root without a member result for this frame.
static const uint kCountMemberStaleWord = 9;
// The foliage visibility path (FoliageVisibility.hlsli): numbers and pose groups asked for, objects without room (drawn as before),
// pixels listed, IDs that name no draw or vertex, and IDs of draws not lit.
static const uint kCountFoliageNumbersWord = 10;
static const uint kCountFoliagePoseGroupsWord = 11;
static const uint kCountFoliageRasterWord = 12;
static const uint kCountFoliagePixelsWord = 13;
static const uint kCountFoliageBadIdsWord = 14;
static const uint kCountFoliageUnlitWord = 15;
// One bad ID: its two words, then the draws numbered and the vertices of the draw it names.
static const uint kCountFoliageBadIdWord = 44;

#endif  // DCLF_BUILD_DRAWS_LAYOUT_HLSLI
