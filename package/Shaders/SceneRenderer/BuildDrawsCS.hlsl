// Culls the frame's draw inputs and writes their indirect draw sequences (DrawSequence, Records.h).

#include "Common/DCLFPlacement.hlsli"
#include "Common/DeviceRef.hlsli"

#include "Common/LinearDispatch.hlsli"
#include "DrawcallLimitFix/PortalPrograms.hlsli"
#include "DrawcallLimitFix/PortalQueries.hlsli"
#include "ORGModuleServices/HzbTest.hlsli"
#include "ORGModuleServices/RetestList.hlsli"
#include "ORGModuleServices/ViewCull.hlsli"
#include "SceneRenderer/BuildDrawsLatch.hlsli"
#include "SceneRenderer/FadeRoots.hlsli"
#include "SceneRenderer/FoliageVisibility.hlsli"

cbuffer BuildDrawsPush : register(b0)
{
	BuildDrawsConstants Push;
}

// The view being built: from the push constants, or from ShadowViews' row.
static uint SequencesIndex;
static uint CountIndex;
static uint BucketCountsIndex;
static uint BucketCountsBase;  // bytes: a face's first word in face-major bucket counts
// A shadow view's shared caster rows, and each object's first row in them. 0 elsewhere.
static uint CasterRowsIndex;
static uint CasterFirstsIndex;
// The main view's foliage drawn as IDs (FoliageVisibility.hlsli). 0 elsewhere.
static uint FoliageRecordsIndex;
static uint FoliageNumbersIndex;

// Its values. cullFlags has the pass's phase, and bucketTableOffset the phase's table.
static BuildDrawsLatch Latch;

// As DCLFAlphaFadeFrom (DCLFObjects.hlsli) finds it.
FadeNodeState RootState(uint a_root, FadeRootStatic a_row)
{
	if (Latch.fadeStatesIndex != 0) {
		StructuredBuffer<FadeNodeState> fadeStates = ResourceDescriptorHeap[Latch.fadeStatesIndex];
		const FadeNodeState state = fadeStates[a_root];
		if (state.Generation == a_row.Generation)
			return state;
	}
	if (Latch.fadeSeedsIndex != 0) {
		StructuredBuffer<FadeRootStatic> seeds = ResourceDescriptorHeap[Latch.fadeSeedsIndex];
		FadeRootStatic seed;
		if (FadeSeedOf(seeds, a_root, a_row, seed))
			return seed.Initial;
	}
	return FadeUnseededState(a_row);
}

// Whether a fade root decides on its members' draws, and whether it drops them: FadeStateCS's verdict, else its seed's. Without either, a
// root at fade 0 or fadeAmount 0 draws nothing at any distance, as OnVisible stops at it. A root of another class, or of LOD type 6,
// ignores fadeAmount.
bool RootDecides(uint a_root, out bool a_hidden)
{
	a_hidden = false;
	if (min(~a_root, Push.fadeRootsIndex) == 0u)
		return false;
	StructuredBuffer<FadeRootStatic> fadeRoots = ResourceDescriptorHeap[Push.fadeRootsIndex];
	const FadeRootStatic row = fadeRoots[a_root];
	if (row.Generation == 0)
		return false;
	const FadeNodeState state = RootState(a_root, row);
	if ((state.Verdict & kFadeVerdictServiced) != 0) {
		a_hidden = (state.Verdict & kFadeVerdictDrawn) == 0;
		return true;
	}
	const bool unstepped = state.Frame == 0;
	const bool takesAmount = (row.Bits & 3u) != 3u && ((state.Levels >> 8) & 0xFu) != 6u;
	a_hidden = (unstepped && !(state.CurrentFade > 0.0)) || (takesAmount && row.FadeAmount == 0.0);
	return a_hidden;
}

bool RootFading(uint a_root)
{
	if (a_root == 0xFFFFFFFFu)
		return false;
	StructuredBuffer<FadeRootStatic> fadeRoots = ResourceDescriptorHeap[Push.fadeRootsIndex];
	const FadeRootStatic row = fadeRoots[a_root];
	return RootState(a_root, row).CurrentFade < 1.0;
}

// The level a LOD skin is drawn at, its root's (+0x152 & 0xF), as GetRenderPasses gives every view's pass. 3 without a root's state.
// a_copy, main views only: the root crosses levels, so the hint-10 copy (what level L+1 draws and L does not) is drawn too, with the
// cross-fade factor as alpha.
uint LodLevel(uint a_root, bool a_main, out bool a_copy)
{
	a_copy = false;
	// ~a_root is zero only for the no-root sentinel. One compare for all three (docs/development/shader-rules.md).
	if (min(~a_root, min(Push.fadeRootsIndex, Latch.fadeStatesIndex)) == 0u)
		return 3;
	StructuredBuffer<FadeRootStatic> fadeRoots = ResourceDescriptorHeap[Push.fadeRootsIndex];
	const FadeRootStatic row = fadeRoots[a_root];
	const FadeNodeState state = RootState(a_root, row);
	const uint level = min(state.Levels & 0xFu, 3u);
	a_copy = a_main && ((state.Levels >> 8) & 0x70u) != 0x20u && level < 3 && int(state.Blend * 31.0) > 0;
	return level;
}

// As OnVisible in a cull without cameraRelatedUpdates, such as the occlusion maps': an unsettled root recurses only while its fade is
// above 0 and its fadeAmount is not 0.
bool FadedOutOfOcclusion(uint a_root)
{
	if (a_root == 0xFFFFFFFFu)
		return false;
	StructuredBuffer<FadeRootStatic> fadeRoots = ResourceDescriptorHeap[Push.fadeRootsIndex];
	const FadeRootStatic row = fadeRoots[a_root];
	const FadeNodeState state = RootState(a_root, row);
	if ((state.Flags & kFadeFlagSettled) != 0 && row.FadeAmount == 1.0 && state.CurrentFade == 1.0)
		return false;
	return !(state.CurrentFade > 0.0) || row.FadeAmount == 0.0;
}

// Far above what the CPU writes: a count read from a stale or unwritten region would otherwise loop until the device is lost.
static const uint kMaxLatchRegionEntries = 1024;

struct PlacementRows
{
	float4 rows[10];
};
static const uint kObjectBoundRow = 6;        // Mirrors offsetof(BindlessPlacement, bound) / 16
static const uint kObjectSunEntryRow = 7;     // Mirrors offsetof(BindlessPlacement, sunEntry) / 16
static const uint kObjectFadeNodeRow = 8;     // Mirrors offsetof(BindlessPlacement, lodFadeNode) / 16
static const uint kPixelObjectRowBytes = 48;  // Mirrors kPixelObjectRowBytes
float4 ObjectRow(uint a_object, uint a_row)
{
	StructuredBuffer<PlacementRows> placements = ResourceDescriptorHeap[Latch.placementsIndex];
	return placements[a_object].rows[a_row];
}

// GetRenderPasses registers no pass for a decal whose distance fade is over: the alpha of the frame's row, which the depth segment
// wrote first (DCLFObjects.hlsli, DCLFPixelObjectRow: MaterialData.z). Only a decal that fades by distance is asked.
bool DecalFadedOut(uint a_object)
{
	// A null ref counts no rows.
	if (a_object >= Latch.frameRowsCount)
		return false;
	if ((uint(max(ObjectRow(a_object, kObjectFadeNodeRow).w, 0.0)) & kLodFadeDecal) == 0u)
		return false;
	return DeviceLoadUniform(float, DeviceRefAdd(Latch.frameRowsRef, a_object * kPixelObjectRowBytes + 8)) <= 0.0;
}

void LoadViewLatch(uint a_offset)
{
	FoliageRecordsIndex = 0;
	FoliageNumbersIndex = 0;
	Latch = BuildDrawsLatchAt(Push.latchIndex, a_offset);
	Latch.cullFlags = (Latch.cullFlags & ~0xF0u) | (Push.phaseBits & 0xF0u);
	// Each depth phase has its own bucket table.
	if (((Push.phaseBits >> 4) & 0xFu) == 2)
		Latch.bucketTableOffset = Latch.phaseTwoBucketTableOffset;
}

void LoadLatch()
{
	SequencesIndex = Push.sequencesIndex;
	CountIndex = Push.countIndex;
	BucketCountsIndex = Push.bucketCountsIndex;
	BucketCountsBase = 0;
	CasterRowsIndex = 0;
	CasterFirstsIndex = 0;
	LoadViewLatch(Push.latchOffset);
}

// Whether the bound meets every active plane of two sets of six. a_masks holds each set's active planes.
bool InsidePlaneSets(ByteAddressBuffer a_latch, uint2 a_masks, uint a_planes, float3 a_centre, float a_radius)
{
	bool inside = true;
	[loop] for (uint p = 0; p < 12 && inside; ++p)
	{
		const uint mask = p < 6 ? a_masks.x : a_masks.y;
		if ((mask & (1u << (p % 6))) == 0)
			continue;
		const float4 plane = asfloat(a_latch.Load4(a_planes + p * 16));
		inside = dot(plane.xyz, a_centre) - plane.w >= -a_radius;
	}
	return inside;
}

// Light Limit Fix's shadow mask, as the main pass selects it: lights whose sphere and planes contain the bound, less those that skip
// landscape and portal-strict lights whose gate the object does not pass.
uint LocalShadowMask(float3 a_centre, float a_radius, bool a_landscape, uint a_object)
{
	ByteAddressBuffer latch = ResourceDescriptorHeap[Push.latchIndex];
	const uint volumes = min(latch.Load(Latch.localShadowOffset), kMaxLatchRegionEntries);
	uint mask = 0;
	[loop] for (uint v = 0; v < volumes; ++v)
	{
		const uint record = Latch.localShadowOffset + kSunRegionHeader + v * sizeof(GpuShadowVolume);
		const uint4 head = latch.Load4(record);  // plane masks, mask bit, landscape
		const uint landscapeSkip = a_landscape && head.w == 0 ? 1u : 0u;
		if (((mask & head.z) | landscapeSkip) != 0u)
			continue;
		const float4 sphere = asfloat(latch.Load4(record + 16));
		const float3 offset = a_centre - sphere.xyz;
		const float reach = sphere.w + a_radius;
		if (dot(offset, offset) > reach * reach)
			continue;
		bool inside = InsidePlaneSets(latch, head.xy, record + 32, a_centre, a_radius);
		const uint portalContext = latch.Load(record + 224);
		if (inside && portalContext != 0 && StrictGateRejects(Latch.strictGatesIndex, Push.objectGatesIndex, portalContext - 1, a_object, a_centre, a_radius))
			inside = false;
		if (inside)
			mask |= head.z;
	}
	return mask;
}

// SunAccumulation's sphere test.
bool InSunCascades(float3 a_centre, float a_radius)
{
	ByteAddressBuffer latch = ResourceDescriptorHeap[Push.latchIndex];
	const uint cascades = min(latch.Load(Latch.sunCascadeOffset), kMaxLatchRegionEntries);
	[loop] for (uint c = 0; c < cascades; ++c)
	{
		const uint record = Latch.sunCascadeOffset + kSunRegionHeader + c * sizeof(GpuCascade);
		if (InsidePlaneSets(latch, latch.Load2(record), record + 16, a_centre, a_radius))
			return true;
	}
	return false;
}

// Without a process there is no verdict.
bool OutsideSunEntry(float4 a_entry)
{
	if (Latch.sunEntryOffset == 0)
		return false;
	ByteAddressBuffer latch = ResourceDescriptorHeap[Push.latchIndex];
	const uint processes = min(latch.Load(Latch.sunEntryOffset), kMaxLatchRegionEntries);
	if (processes == 0)
		return false;
	[loop] for (uint process = 0; process < processes; ++process)
	{
		const uint record = Latch.sunEntryOffset + kSunRegionHeader + process * sizeof(SunEntryProcess);
		const uint mask = latch.Load(record);
		bool outside = false;
		[loop] for (uint p = 0; p < 6 && !outside; ++p)
		{
			if ((mask & (1u << p)) == 0)
				continue;
			const float4 plane = asfloat(latch.Load4(record + 16 + p * 16));
			outside = dot(plane.xyz, a_entry.xyz) - plane.w < -(a_entry.w + Latch.cullEye.w);
		}
		if (!outside)
			return false;
	}
	return true;
}

static const uint kNoPipeline = 0xFFFFFFFFu;  // Mirrors SceneRenderer::kNoPipeline
uint DrawPipeline(uint a_input)
{
	if (Latch.pipelineMapOffset == 0)
		return a_input;
	ByteAddressBuffer latch = ResourceDescriptorHeap[Push.latchIndex];
	return latch.Load(Latch.pipelineMapOffset + a_input * 4);
}

uint CullMode() { return Latch.cullFlags & 0xF; }
// 1 is depth phase 1, against last frame's HZB. 2 is depth phase 2, against this frame's over what phase 1 rejected. 3 is the colour
// segment, which reads what the two decided.
uint CullPhase() { return (Latch.cullFlags >> 4) & 0xF; }
static const uint kPhaseSingle = 0;
static const uint kPhaseOne = 1;
static const uint kPhaseTwo = 2;
static const uint kPhaseColour = 3;

// A deferred range object's (water's) verdict. Only the diagnostic capture reads it (Features/Water/Diagnostics/WaterShapes.h).
static const uint kDeferredFrustum = kVisibilityRejectedFinal;    // Mirrors kDeferredFrustum
static const uint kDeferredOccluded = kVisibilityOccludedRetest;  // Mirrors kDeferredOccluded: the HZB. Final: no phase 2 runs over deferred inputs
static const uint kDeferredUndrawable = kVisibilityUnpublished;   // Mirrors kDeferredUndrawable: the input has no drawable key
// The world map hides the world: 1 where kObjectMapHidden drops an input.
uint MapHides() { return (Latch.cullFlags >> kCullMapHidesShift) & 1; }
// A LOD cross-fade copy: the pixel stage uses the cross-fade factor as alpha.
static const uint kObjectCrossfadeCopy = 1u << 30;  // Mirrors kCrossfadeCopyBit
// The key word a view reads: 0 for pipeline and rows, 1 for a caster's shadow key, 2 and 3 for an occlusion map's keys.
uint KeyWord() { return (Latch.cullFlags >> kCullKeyShift) & 3; }

// Object flags (Records.h).
static const uint kObjectMapHiddenShift = 23;
static const uint kObjectMapHidden = 1u << kObjectMapHiddenShift;  // Mirrors kObjectMapHidden
static const uint kObjectSunTest = 1u << 26;                       // Mirrors kObjectSunTest
static const uint kObjectSunMiss = 1u << 31;                       // Mirrors kObjectSunMiss
static const uint kObjectLocalShadowShift = 26;                    // Mirrors kObjectLocalShadowShift
static const uint kObjectLandscapeLights = 1u << 29;               // Mirrors kObjectLandscapeLights
// Phase 1 drops it past its fade root's fade-out distance unless it was in view last frame.
static const uint kObjectFadeTest = 1u << 27;  // Mirrors kObjectFadeTest
// A resident tree, dropped by phase 1 where BSTreeNode::OnVisible's height test would.
static const uint kObjectHeightTest = 1u << 28;  // Mirrors kObjectHeightTest
// Never an occluder or depth input. The colour segment tests it once against this frame's HZB and stages it with its ordinal, by which
// DecalSortCS puts a bucket's decals in the engine's order.
static const uint kObjectDecal = 1u << 7;  // Mirrors kObjectDecal
// With kObjectDecal this is kObjectFocusOnly.
static const uint kObjectShadowOnly = 1u << 24;                         // Mirrors kObjectShadowOnly
static const uint kObjectFocusOnly = kObjectShadowOnly | kObjectDecal;  // Mirrors kObjectFocusOnly
static const uint kObjectDecalGroupShift = 20;                          // Mirrors kObjectDecalGroupShift
// Without kObjectDecal: 1 is Terrain Blending's terrain, 2 the meshes it redraws after. The depth segment sends a group 1 draw within the
// near distance to its bucket's twin.
uint TerrainGroup(uint a_flags) { return (a_flags & kObjectDecal) != 0 ? 0 : (a_flags >> kObjectDecalGroupShift) & 3; }
// The CPU pipeline draws it.
static const uint kObjectForward = 0x80000000u;  // Mirrors kObjectForward
static const uint kBucketFoliage = 0x20000000u;  // Mirrors FoliageLayout::kZBucketFoliage. A Z-prepass bucket whose pixel stage writes IDs
// Matches TerrainBlending.cpp's test exactly.
bool TerrainNearOf(float4 a_bound) { return distance(a_bound.xyz, Latch.terrainNear.xyz) - a_bound.w <= Latch.terrainNear.w; }
// PlainBucketPlan::map (Resources.h): a header with each section's bucket count, then the sections. A section holds each set index's
// bucket, then each bucket's first sequence and capacity.
static const uint kNoPlainBucket = 0xFFFFFFFFu;                              // Mirrors Draws::kNoBucket.
static const uint kMainSection = 1, kTerrainSection = 2, kDecalSection = 3;  // their header words
// One section per deferred range follows (Resources.h, DeferredMapHeaderWord).
static const uint kDeferredSection = 4;
static const uint kDeferredRanges = 2;  // Mirrors Draws::kDeferredRanges
// In a main bucket's capacity: compute passes light its foliage that has a record.
static const uint kPlainBucketFoliage = 0x80000000u;  // Mirrors FoliageLayout::kMainBucketFoliage
// False for none.
bool PlainBucketOf(uint a_section, uint a_set, out uint a_bucket, out uint2 a_range, out uint a_countWord)
{
	a_bucket = kNoPlainBucket;
	a_range = uint2(0, 0);
	a_countWord = 0;
	ByteAddressBuffer latch = ResourceDescriptorHeap[Push.latchIndex];
	const uint sets = Latch.plainMapOffset != 0 ? latch.Load(Latch.plainMapOffset) : 0u;
	if (a_set >= sets)
		return false;
	uint section = Latch.plainMapOffset + kPlainMapHeaderWords * 4;
	uint earlier = 0;
	[loop] for (uint s = kMainSection; s < a_section; ++s)
	{
		const uint buckets = latch.Load(Latch.plainMapOffset + 4 * s);
		if (buckets != 0)
			section += (sets + 2 * buckets) * 4;
		earlier += buckets;
	}
	a_bucket = latch.Load(section + a_set * 4);
	// kNoPlainBucket is past every section's count, so one unsigned compare also drops a bucket the section does not have.
	if (a_bucket >= latch.Load(Latch.plainMapOffset + 4 * a_section))
		return false;
	a_countWord = earlier + a_bucket;
	a_range = latch.Load2(section + (sets + 2 * a_bucket) * 4);
	return true;
}

// Takes the next slot of a plain bucket. False when the bucket is full, counted at a_lost.
bool TakePlainSlot(uint a_countWord, uint a_capacity, uint a_lost, out uint a_slot)
{
	RWByteAddressBuffer plainCounts = ResourceDescriptorHeap[Push.plainCountsIndex];
	plainCounts.InterlockedAdd(a_countWord * 4, 1, a_slot);
	if (a_slot < a_capacity)
		return true;
	RWByteAddressBuffer count = ResourceDescriptorHeap[CountIndex];
	uint scratch;
	count.InterlockedAdd(a_lost, 1, scratch);
	return false;
}

GeometryDraw GeometryAt(ByteAddressBuffer a_geometries, uint a_index) { return a_geometries.Load<GeometryDraw>(a_index * sizeof(GeometryDraw)); }
// Address, size, then stride or index count.
uint4 VertexWords(GeometryDraw a_geometry) { return uint4(a_geometry.vertexBufferRef, a_geometry.vertexBufferSize, a_geometry.vertexStride); }
uint4 IndexWords(GeometryDraw a_geometry) { return uint4(a_geometry.indexBufferAddress, a_geometry.indexBufferSize, a_geometry.indexCount); }
static const uint kNoNextRange = 0xFFFFFFFFu;  // Mirrors kNoNextRange
// An input's ranges word (Records.h). 0 draws its whole geometry once.
// A chain (object LOD's shown segments) links every slot from the first, with the count in the low bits. A count of 0 draws nothing.
static const uint kRangeChain = 1u << 15;  // Mirrors kRangeChain
// A LOD skin's level draws the first GeometryDraw::lodEnds of the indices, and level 3 all of them.
static const uint kRangeLod = 1u << 14;              // Mirrors kRangeLod
static const uint kRangeChainCount = kRangeLod - 1;  // Mirrors kRangeChainCount
// 4-byte packed. Words 1-18 are the push data, laid out as DrawLayout.h's kDrawPush*. The pad keeps pushed addresses 8-byte aligned for
// BasicRHI. Slot 1's vertex view is a face shape's positions, else slot 0 again.
static const uint kSequenceStride = 112;          // Mirrors sizeof(DrawSequence)
static const uint kSequenceDrawOffset = 92;       // Mirrors kSequenceDrawOffset
static const uint kSequenceFirstInstance = 108;   // Mirrors offsetof(DrawSequence, firstInstance)
static const uint kPipelineRowPermutation = 512;  // Mirrors kPipelineRowPermutation
static const uint kMaterialRowPS = 256;           // Mirrors kMaterialRowPS
static const uint kIndexFormatR16 = 57;           // Mirrors detail::kIndexFormatR16: DXGI_FORMAT_R16_UINT
static const uint kNoStream = 0xFFFFFFFFu;        // Mirrors kNoStreamRow

// Reserves an object's draw numbers and posed vertices in the depth phases, and starts their records. Returns the first number, or
// kFoliageNumbers when the object is drawn as triangles.
uint FoliageVertices(uint4 a_vertexBuffer) { return min(a_vertexBuffer.z / max(a_vertexBuffer.w, 1u), 65536u); }
uint FoliageGroups(uint a_vertices) { return (a_vertices + kFoliagePoseGroup - 1) / kFoliagePoseGroup; }
uint ReserveFoliage(RWByteAddressBuffer a_count, ByteAddressBuffer a_geometries, uint a_object, uint a_links, uint a_geometry, bool a_chain)
{
	RWByteAddressBuffer numbers = ResourceDescriptorHeap[FoliageNumbersIndex];
	uint first = kFoliageNumbers;
	[branch] if (a_links <= kFoliageMaxLinks)
	{
		// The first draw of each vertex buffer poses it for the others.
		uint groups = 0;
		uint geometry = a_geometry;
		uint2 previous = uint2(0, 0);
		[loop] for (uint i = 0; i < min(a_links, kFoliageMaxLinks) && geometry != kNoNextRange; ++i)
		{
			const GeometryDraw draw = GeometryAt(a_geometries, geometry);
			const uint4 vertexBuffer = VertexWords(draw);
			if (i == 0 || any(vertexBuffer.xy != previous))
				groups += FoliageGroups(FoliageVertices(vertexBuffer));
			previous = vertexBuffer.xy;
			if (a_chain)
				geometry = draw.nextRange;
		}
		uint number, pose;
		a_count.InterlockedAdd(kCountFoliageNumbersWord * 4, a_links, number);
		a_count.InterlockedAdd(kCountFoliagePoseGroupsWord * 4, groups, pose);
		const bool room = number + a_links <= kFoliageNumbers && pose + groups <= Push.foliagePoseGroups;
		RWByteAddressBuffer records = ResourceDescriptorHeap[FoliageRecordsIndex];
		geometry = a_geometry;
		uint poser = number, posed = 0;
		// Every number below the count gets a record, so that none is an earlier frame's.
		[loop] for (uint j = 0; j < min(a_links, kFoliageMaxLinks) && number + j < kFoliageNumbers; ++j)
		{
			const bool drawn = room && geometry != kNoNextRange;
			const GeometryDraw draw = GeometryAt(a_geometries, geometry != kNoNextRange ? geometry : a_geometry);
			const uint4 vertexBuffer = VertexWords(draw);
			if (drawn && j != 0 && any(vertexBuffer.xy != previous)) {
				pose += posed;
				poser = number + j;
			}
			previous = vertexBuffer.xy;
			const uint vertices = FoliageVertices(vertexBuffer);
			posed = FoliageGroups(vertices);
			const uint base = (number + j) * kFoliageRecordStride;
			records.Store4(base + kFoliageRecordObject, uint4(drawn ? a_object : kFoliageNoObject, pose, vertices, poser));
			records.Store(base + kFoliageRecordBucket, 0);
			if (a_chain && geometry != kNoNextRange)
				geometry = draw.nextRange;
		}
		if (room)
			first = number;
	}
	if (first == kFoliageNumbers) {
		uint scratch;
		a_count.InterlockedAdd(kCountFoliageRasterWord * 4, 1, scratch);
	}
	numbers.Store(a_object * 4, first);
	return first;
}

// kFoliageNumbers when the depth phases gave the draw no record this frame. The word of an object they did not see is an old one, so the
// record must be one of this frame's and the object's own.
uint FoliageNumber(RWByteAddressBuffer a_count, uint a_object, uint a_link)
{
	RWByteAddressBuffer numbers = ResourceDescriptorHeap[FoliageNumbersIndex];
	RWByteAddressBuffer records = ResourceDescriptorHeap[FoliageRecordsIndex];
	const uint number = numbers.Load(a_object * 4) + a_link;
	if (number >= min(a_count.Load(kCountFoliageNumbersWord * 4), kFoliageNumbers))
		return kFoliageNumbers;
	return records.Load(number * kFoliageRecordStride + kFoliageRecordObject) == a_object ? number : kFoliageNumbers;
}
uint2 AddressOf(uint a_lo, uint a_hi, uint a_offset)
{
	const uint lo = a_lo + a_offset;
	return uint2(lo, a_hi + (lo < a_lo ? 1 : 0));
}

// The part of a DrawSequence that the pulled vertex stage reads.
void StoreCasterRow(RWByteAddressBuffer a_rows, uint a_row, uint a_technique, uint4 a_rowWords, uint a_objectWord, uint4 a_vertexBuffer, uint4 a_streamBuffer)
{
	const uint base = a_row * kSequenceStride;
	a_rows.Store(base + 0, a_technique);
	a_rows.Store4(base + 4, a_rowWords);
	a_rows.Store(base + 20, a_objectWord);
	a_rows.Store4(base + 24, a_vertexBuffer);
	a_rows.Store4(base + 40, a_streamBuffer);
}

// A plain indexed draw from the index pool, with the bucket slot as first instance.
void StoreShadowSequence(RWByteAddressBuffer sequences, uint slot, uint instance, uint4 rows, uint objectIndex, uint4 vertexBuffer,
	uint4 streamBuffer, uint4 indexBuffer, uint indexCount, uint firstIndex, uint a_geometry)
{
	const uint base = slot * kSequenceStride;
	ByteAddressBuffer poolFirsts = ResourceDescriptorHeap[Push.poolFirstsIndex];
	const uint poolFirst = poolFirsts.Load(a_geometry * 4);
	const bool pooled = poolFirst != 0xFFFFFFFFu;
	StoreCasterRow(sequences, slot, 0, rows, objectIndex, vertexBuffer, streamBuffer);
	// Unread in a shadow view, whose layout maps only the material row and object word.
	sequences.Store(base + 56, 0);  // the pad
	sequences.Store4(base + 60, uint4(AddressOf(rows.x, rows.y, kPipelineRowPermutation), AddressOf(rows.z, rows.w, kMaterialRowPS)));
	sequences.Store4(base + 76, uint4(indexBuffer.xyz, kIndexFormatR16));
	sequences.Store4(base + kSequenceDrawOffset, uint4(pooled ? indexCount : 0, 1, pooled ? poolFirst + firstIndex : 0, 0));
	sequences.Store(base + kSequenceFirstInstance, instance);
#if defined(DCLF_BOUND_ROWS)
	// The colour draws' command signature binds the rows from the addresses before the draw's arguments (DrawLayout.h,
	// kSequenceBoundRowsOffset). No draw reads the index buffer view they replace.
	sequences.Store4(base + kSequenceDrawOffset - 16, rows);
#elif !defined(__spirv__)
	// D3D12's SV_InstanceID does not count the first instance, so the plain draws' command signature also writes this word into the push data.
	sequences.Store(base + kSequenceDrawOffset - 4, instance);
#endif
}

// A shadow view's arguments go in its own buffer, and everything about the object in one shared caster row, laid out as the pulled
// vertex stage reads a DrawSequence. The first word is D3D12's draw push word, since SV_InstanceID does not count the first instance.
static const uint kShadowDrawStride = 24;  // Mirrors kShadowDrawBytes

void StoreShadowDraw(RWByteAddressBuffer a_draws, uint a_slot, uint a_row, uint a_indexCount, uint a_firstIndex, uint a_geometry)
{
	ByteAddressBuffer poolFirsts = ResourceDescriptorHeap[Push.poolFirstsIndex];
	const uint poolFirst = poolFirsts.Load(a_geometry * 4);
	const bool pooled = poolFirst != 0xFFFFFFFFu;
	const uint base = a_slot * kShadowDrawStride;
	a_draws.Store(base, a_row);
	a_draws.Store4(base + 4, uint4(pooled ? a_indexCount : 0, 1, pooled ? poolFirst + a_firstIndex : 0, 0));
	a_draws.Store(base + 20, a_row);
}

// One row per draw it can make (Records.h's RangeDraws).
uint CasterSpan(uint a_ranges)
{
	if ((a_ranges & kRangeChain) != 0)
		return a_ranges & kRangeChainCount;
	return (a_ranges & kRangeLod) != 0 ? 2u : 1u;
}

uint4 RowsOf(uint a_rows)
{
	const uint2 pipelineRow = Push.pipelineRowStride ? AddressOf(Latch.pipelineRowsLo, Latch.pipelineRowsHi, (a_rows >> 16) * Push.pipelineRowStride) : uint2(0, 0);
	const uint2 materialRow = AddressOf(Latch.materialRowsLo, Latch.materialRowsHi, (a_rows & 0xFFFFu) * Push.materialRowStride);
	return uint4(pipelineRow, materialRow);
}

// Appends a deferred range object's draw to its set index's bucket in each deferred range. A ranged shape (sub-index LOD water) draws once
// per range on its chain.
void AppendDeferred(uint a_set, uint4 a_rows, uint a_objectWord, uint a_geometry, uint a_ranges, uint a_streamIndex)
{
	ByteAddressBuffer geometries = ResourceDescriptorHeap[Latch.geometriesIndex];
	RWByteAddressBuffer sequences = ResourceDescriptorHeap[SequencesIndex];
	const bool chain = (a_ranges & kRangeChain) != 0;
	// The cap keeps a stale or cyclic chain from walking 16383 links.
	const uint links = chain ? min(a_ranges & kRangeChainCount, 1024u) : 1u;
	const bool streamed = a_streamIndex != kNoStream;
	const uint4 streamBuffer = streamed ? VertexWords(GeometryAt(geometries, a_streamIndex)) : uint4(0, 0, 0, 0);
	bool any = false;
	[loop] for (uint r = 0; r < kDeferredRanges; ++r)
	{
		uint bucket, countWord;
		uint2 range;
		if (!PlainBucketOf(kDeferredSection + r, a_set, bucket, range, countWord))
			continue;  // the set index does not draw in this range
		any = true;
		uint geometry = a_geometry;
		[loop] for (uint link = 0; link < links && geometry != kNoNextRange; ++link)
		{
			const GeometryDraw draw = GeometryAt(geometries, geometry);
			uint taken;
			if (TakePlainSlot(countWord, range.y, kCountDeferredDroppedWord * 4, taken)) {
				const uint4 vertexBuffer = VertexWords(draw);
				StoreShadowSequence(sequences, range.x + taken, taken, a_rows, a_objectWord, vertexBuffer, streamed ? streamBuffer : vertexBuffer, IndexWords(draw),
					draw.indexCount, draw.firstIndex, geometry);
			}
			geometry = draw.nextRange;
		}
	}
	// Nobody draws it.
	if (!any) {
		RWByteAddressBuffer count = ResourceDescriptorHeap[CountIndex];
		uint scratch;
		count.InterlockedAdd(kCountDeferredDroppedWord * 4, 1, scratch);
	}
}

bool Culled(float3 boundCentre, float boundRadius)
{
	// Absolute planes, so the margin keeps rounding from culling.
	[unroll] for (uint p = 0; p < 6; ++p)
	{
		if ((Latch.cullPlaneMask & (1u << p)) && ViewCullPlaneReject(Latch.cullPlanes[p], boundCentre, boundRadius, Latch.cullEye.w))
			return true;
	}
	// Corners project eye-relative, so large terms never cancel in float. A clamped shadow view pancakes casters in front of its near plane
	// onto it, so keep them.
	const precise float3 centre = boundCentre - Latch.cullEye.xyz;
	return ViewCullCornersReject(RowsMatrix(Latch.viewProj), centre, boundRadius, (Latch.cullFlags & kCullNoNearPlane) == 0);
}

// A point light hemisphere is culled by the light's sphere and equatorial plane, as BSParabolicCullingProcess does. Front takes
// ViewCullParabolicMask's codes 1 and 3, back takes 2 and 3.
bool ParabolicRejected(float3 a_centre, float a_radius)
{
	// Absolute, so the margin grows the sphere. The plane moves only for the back hemisphere, whose test a bound near the plane can fail.
	const bool back = (Latch.cullFlags & kCullParabolicBack) != 0;
	const float4 sphere = float4(Latch.cullPlanes[0].xyz, Latch.cullPlanes[0].w + Latch.cullEye.w);
	const float4 plane = float4(Latch.cullPlanes[1].xyz, Latch.cullPlanes[1].w + (back ? Latch.cullEye.w : 0.0));
	const uint code = ViewCullParabolicMask(float4(a_centre, a_radius), sphere, plane, (Latch.cullFlags & kCullParabolicBothSides) != 0);
	return back ? (code & 2u) == 0 : (code & 1u) == 0;
}

// The engine's bound can be a little too small: a skinned bound may miss parts of a pose, and leaf animation and tree wind move
// vertices in the vertex shader. Neither has a known limit here, so 5% is an allowance and no proof.
static const float kOcclusionBoundScale = 1.05;

// Depth phase 1 projects with the camera that drew the HZB when its latch names one, so bound and depths are in the same view.
bool Occluded(float3 boundCentre, float boundRadius)
{
	HzbView view;
	view.ViewProj = RowsMatrix(Latch.viewProj);
	view.Eye = Latch.cullEye.xyz;
	if (Latch.pyramidCameraOffset != 0 && CullPhase() == kPhaseOne) {
		ByteAddressBuffer latch = ResourceDescriptorHeap[Push.latchIndex];
		const GpuPyramidCamera camera = latch.Load<GpuPyramidCamera>(Latch.pyramidCameraOffset);
		view.ViewProj = RowsMatrix(camera.viewProj);
		view.Eye = camera.eye;
	}
	view.Index = Push.hzbIndex;
	view.BaseSize = HzbUnpackSize(Push.hzbSizePacked);
	view.Mips = Push.hzbMips;
	view.UvScale = HzbUnpackUvScale(Latch.hzbUvScalePacked);
	return HzbTestSphere(view, boundCentre, boundRadius * kOcclusionBoundScale).Occluded;
}

// For a phase 1 input in view. Returns whether its root's fade dropped it.
bool StampFrustum(DrawInput a_input)
{
	bool fadeHidden = false;
	RWByteAddressBuffer frustumStamps = ResourceDescriptorHeap[Push.frustumIndex];
	const uint fadeRoot = a_input.fadeRoot;
	bool decided = false;
	// Without a state binding the distance test below decides.
	if (min(~fadeRoot, min(Push.fadeRootsIndex, Latch.fadeStatesIndex)) != 0)
		decided = RootDecides(fadeRoot, fadeHidden);
	// OnVisible snaps the fade of a root not in view last frame to 0 past its fade-out distance. Last frame is the last render that stamped.
	const float4 fade = float4(ObjectRow(a_input.objectIndex, kObjectFadeNodeRow).xyz, a_input.fadeDistance);
	if (!decided && (a_input.flags & kObjectFadeTest) != 0 && fade.w != 0.0 && Latch.fadeEye.w != 0.0) {
		const uint previous = frustumStamps.Load(a_input.objectIndex * 4);
		const bool wasInView = (previous & kFrustumStampMask) == Latch.previousVisibilityStamp;
		const bool wasHidden = wasInView && (previous & kFrustumFadeHidden) != 0;
		// AE 105506 scales the distance by the camera's LOD factor for a positive fade distance, or by a constant for a negative one.
		const float distance = length(fade.xyz - Latch.fadeEye.xyz) * (fade.w > 0.0 ? Latch.fadeEye.w : 1.0);
		fadeHidden = distance > abs(fade.w) && (!wasInView || wasHidden);
	}
	frustumStamps.Store(a_input.objectIndex * 4, Latch.visibilityStamp | (fadeHidden ? kFrustumFadeHidden : 0));
	return fadeHidden;
}

bool MemberResultStale(uint objectIndex)
{
	if (Push.memberResultsIndex == 0)
		return true;
	StructuredBuffer<uint2> results = ResourceDescriptorHeap[Push.memberResultsIndex];
	return results[objectIndex].x != Latch.visibilityStamp;
}

// The frustum, then the portals and occluders its root is culled through.
bool MainFrustumRejected(uint objectIndex)
{
	if (Push.memberResultsIndex == 0)
		return true;
	StructuredBuffer<uint2> results = ResourceDescriptorHeap[Push.memberResultsIndex];
	const uint2 result = results[objectIndex];
	return result.x != Latch.visibilityStamp || asint(result.y) != 1;
}

// These inputs still need the main camera's cull for kAccumulated, so phase 1 stamps their frustum verdict only.
static const uint kStampOnlyViews = kViewDecal | kViewForward | kViewRefraction | kViewWater;

[numthreads(64, 1, 1)] void ClearPortalQueries(uint3 id : SV_DispatchThreadID) {
	LoadLatch();
	RWStructuredBuffer<PortalQuery> queries = ResourceDescriptorHeap[Push.memberQueriesIndex];
	uint capacity, stride;
	queries.GetDimensions(capacity, stride);
	const uint objectIndex = LinearThread(id.xy, 64);
	if (objectIndex >= capacity)
		return;
	PortalQuery query = (PortalQuery)0;
	query.Flags = kPortalQueryJudged;
	query.Destination = objectIndex;
	query.Generation = Latch.visibilityStamp;
	queries[objectIndex] = query;
}

	[numthreads(64, 1, 1)] void PreparePortalQueries(uint3 id : SV_DispatchThreadID)
{
	LoadLatch();
	const uint draw = id.x;
	if (draw >= Latch.drawCount)
		return;
	ByteAddressBuffer inputs = ResourceDescriptorHeap[Latch.inputsIndex];
	const DrawInput input = inputs.Load<DrawInput>(draw * sizeof(DrawInput));
	// No view bits keeps every input. One unsigned compare, because of AMD's compiler (docs/development/shader-rules.md).
	if ((input.view.mask & (Latch.viewBits | kStampOnlyViews)) < min(Latch.viewBits, 1u))
		return;
	const uint objectIndex = input.objectIndex;
	RWStructuredBuffer<PortalQuery> queries = ResourceDescriptorHeap[Push.memberQueriesIndex];
	uint capacity, stride;
	queries.GetDimensions(capacity, stride);
	if (objectIndex >= capacity)
		return;
	PortalQuery query = (PortalQuery)0;
	query.Bound = ObjectRow(objectIndex, kObjectBoundRow);
	query.Flags = kPortalQueryJudged;
	query.Destination = objectIndex;
	query.Generation = Latch.visibilityStamp;
	query.Program = Culled(query.Bound.xyz, query.Bound.w) ? 0u : 1u;
	const uint programsIndex = Latch.portalProgramsIndex;
	if (query.Program != 0 && programsIndex != 0 && Push.rootProgramsIndex != 0) {
		const uint root = input.fadeRoot;
		if (root != 0xFFFFFFFFu) {
			StructuredBuffer<uint> rootPrograms = ResourceDescriptorHeap[Push.rootProgramsIndex];
			ByteAddressBuffer programs = ResourceDescriptorHeap[programsIndex];
			const uint program = rootPrograms[root];
			if (program < programs.Load(kPortalSetBytes)) {
				query.Program = program;
				query.Flags = 0;
				query.Bound.w = PortalRadiusWithMargin(query.Bound.w, Latch.cullEye.w);
			}
		}
	}
	queries[objectIndex] = query;
}

// The checks before an input's culling. False drops it. a_objectWord gains the sun miss and local shadow bits.
bool InputKept(DrawInput a_input, uint a_drawKey, uint a_phase, inout uint a_objectWord)
{
	// A focus view casts only its target's members.
	if (min(Latch.focusRoot, a_input.fadeRoot ^ (Latch.focusRoot - 1u)) != 0u)
		return false;
	// A hidden actor part casts in the focus views alone.
	if (Latch.focusRoot == 0 && (a_input.flags & kObjectFocusOnly) == kObjectFocusOnly)
		return false;
	if (((a_input.flags >> kObjectMapHiddenShift) & MapHides()) != 0)
		return false;
	const uint objectIndex = a_input.objectIndex;
	// Hidden by its ticket (LightingConstants.h's kHiddenBoundRadius).
	const float4 bound = ObjectRow(objectIndex, kObjectBoundRow);
	if (bound.w < 0.0)
		return false;
	if (a_drawKey == 0xFFFFFFFFu)
		return false;  // no key in the view's family
	if ((Latch.sunState & kSunTestOn) != 0 && (a_input.flags & kObjectSunTest) != 0) {
		if (!InSunCascades(bound.xyz, bound.w + Latch.cullEye.w))
			a_objectWord |= kObjectSunMiss;
	}
	if (Latch.localShadowOffset != 0)
		a_objectWord |= (LocalShadowMask(bound.xyz, bound.w + Latch.cullEye.w, (a_input.flags & kObjectLandscapeLights) != 0, objectIndex) & 0xFu) << kObjectLocalShadowShift;
	// Such as Interior Sun's window panes while their entries are drawn.
	if ((a_input.sunCasterExclusion & Latch.viewExcludedFeatureBits) != 0)
		return false;
	if ((Latch.cullFlags & kCullSunEntry) != 0 && OutsideSunEntry(ObjectRow(objectIndex, kObjectSunEntryRow)))
		return false;
	// Skylighting's occlusion map draws nothing with a bound radius of 32 or less.
	if ((Latch.cullFlags & kCullMinRadius) != 0 && bound.w <= 32.0)
		return false;
	// The engine casts no caster under a fading or faded-out root.
	if (a_phase == kPhaseSingle && Push.fadeRootsIndex != 0 &&
		((Latch.cullFlags & kCullFadeOnVisible) != 0 ? FadedOutOfOcclusion(a_input.fadeRoot) : RootFading(a_input.fadeRoot)))
		return false;
	return true;
}

void BuildInput(uint draw, DrawInput a_input)
{
	ByteAddressBuffer geometries = ResourceDescriptorHeap[Latch.geometriesIndex];
	RWByteAddressBuffer sequences = ResourceDescriptorHeap[SequencesIndex];
	RWByteAddressBuffer count = ResourceDescriptorHeap[CountIndex];
	RWByteAddressBuffer visibility = ResourceDescriptorHeap[Push.visibilityIndex];

	const uint objectIndex = a_input.objectIndex;
	// Its family's key and the shadow row.
	const uint keyWord = KeyWord();
	const uint4 keys = uint4(a_input.pipelineIndex, a_input.view.shadowKey, a_input.view.occlusionKey[0], a_input.view.occlusionKey[1]);
	const uint drawKey = keys[keyWord];
	const uint rowsWord = keyWord != 0 ? a_input.shadowRow : a_input.recordIndex;
	// The drawable bit is the main family's. A shadow view draws every input its bits select.
	const bool drawable = keyWord != 0 || (a_input.flags & kInputDrawable) != 0;
	uint scratch;
	const uint phase = CullPhase();
	uint objectWord = objectIndex;
	if (!InputKept(a_input, drawKey, phase, objectWord))
		return;
	const uint decalGroup = keyWord == 0 && (a_input.flags & kObjectDecal) ? (a_input.flags >> kObjectDecalGroupShift) & 3 : 0;

	if (decalGroup != 0) {
		// The depth segment never submits one.
		if (((1u << phase) & ((1u << kPhaseColour) | (1u << kPhaseSingle))) == 0u)
			return;
		const uint decalOrdinal = a_input.decalOrdinal;
		if (decalOrdinal >= Push.decalStride)
			return;  // never, the range holds every ordinal of the group
		bool culled = !drawable;
		if (drawable && CullMode() != 0) {
			const float4 bound = ObjectRow(objectIndex, kObjectBoundRow);
			// OnVisible stops at a faded-out root, so its decals go with it.
			bool fadeHidden = false;
			RootDecides(a_input.fadeRoot, fadeHidden);
			culled = fadeHidden || DecalFadedOut(objectIndex) || Culled(bound.xyz, bound.w) || (CullMode() >= 2 && Occluded(bound.xyz, bound.w));
		}
		uint decalBucket = 0, decalCountWord = 0;
		uint2 decalBucketRange = uint2(0, 0);
		if (drawable) {
			if (!PlainBucketOf(kDecalSection, a_input.pipelineIndex, decalBucket, decalBucketRange, decalCountWord))
				count.InterlockedAdd(kCountUnplannedWord * 4, 1, scratch);
		}
		const uint4 rows = RowsOf(a_input.recordIndex);
		const uint decalStreamIndex = a_input.streamIndex;
		// A chain has an ordinal per range, from the decal's own.
		const uint decalRanges = a_input.ranges;
		const uint decalLinks = (decalRanges & kRangeChain) != 0 ? (decalRanges & kRangeChainCount) : 1u;
		uint decalGeometry = a_input.geometryIndex;
		[loop] for (uint k = 0; k < decalLinks && decalGeometry != kNoNextRange; ++k)
		{
			if (decalOrdinal + k >= Push.decalStride)
				break;  // never, the range holds every ordinal of the group
			const GeometryDraw geometry = GeometryAt(geometries, decalGeometry);
			const uint4 vertexBuffer = VertexWords(geometry);
			const uint4 decalStream = decalStreamIndex != kNoStream ? VertexWords(GeometryAt(geometries, decalStreamIndex)) : vertexBuffer;
			const uint indexCount = culled ? 0 : geometry.indexCount;
			if (indexCount != 0 && decalBucketRange.y != 0) {
				uint taken;
				if (TakePlainSlot(decalCountWord, decalBucketRange.y, kCountBucketOverflowWord * 4, taken)) {
					// DecalSortCS reads the ordinal as the first instance.
					StoreShadowSequence(sequences, decalBucketRange.x + taken, decalOrdinal + k, rows, objectWord, vertexBuffer, decalStream, IndexWords(geometry), indexCount, geometry.firstIndex,
						decalGeometry);
				}
			}
			decalGeometry = geometry.nextRange;
		}
		// A decal is never drawn in depth.
		if (phase == kPhaseColour)
			visibility.Store(objectIndex * 4, (Latch.visibilityStamp << kVisibilityStampShift) | (culled ? kVisibilityRejectedFinal : (kVisibilityVisible | kVisibilityColourDrawn)));
		return;
	}

	if (keyWord == 0 && (a_input.flags & kObjectForward) != 0)
		return;

	// A deferred range input is culled once, here, and drawn by a later epoch.
	if (keyWord == 0 && (a_input.view.mask & kViewWater) != 0) {
		if (phase != kPhaseColour)
			return;  // the depth segment never submits one
		uint deferredVerdict = drawable ? kVisibilityVisible : kDeferredUndrawable;
		if (drawable && CullMode() != 0) {
			const float4 bound = ObjectRow(objectIndex, kObjectBoundRow);
			if (Culled(bound.xyz, bound.w))
				deferredVerdict = kDeferredFrustum;
			else if (CullMode() >= 2 && Occluded(bound.xyz, bound.w))
				deferredVerdict = kDeferredOccluded;
		}
		const bool deferredCulled = deferredVerdict != kVisibilityVisible;
		visibility.Store(objectIndex * 4, (Latch.visibilityStamp << kVisibilityStampShift) | deferredVerdict | (deferredCulled ? 0u : kVisibilityColourDrawn));
		if (!deferredCulled)
			AppendDeferred(a_input.pipelineIndex, RowsOf(rowsWord), objectWord, a_input.geometryIndex, a_input.ranges, a_input.streamIndex);
		return;
	}

	// Depth and colour must draw the same set: under EQUAL, colour without depth is invisible and depth without colour is a hole.
	// A single phase publishes no verdict, and a shadow view binds no buffer for one.
	uint published = 0;
	[branch] if (phase != kPhaseSingle)
		published = visibility.Load(objectIndex * 4);
	const bool publishedThisFrame = (published >> kVisibilityStampShift) == Latch.visibilityStamp;
	const uint verdict = publishedThisFrame ? (published & kVisibilityVerdictMask) : kVisibilityVisible;
	if (phase == kPhaseTwo && !(publishedThisFrame && verdict == kVisibilityOccludedRetest))
		return;
	if (phase == kPhaseColour && verdict != kVisibilityVisible)
		return;

	bool frustumRejected = false, occlusionRejected = false;
	if (phase != kPhaseColour && CullMode() != 0) {
		count.InterlockedAdd(kCountTestedWord * 4, 1, scratch);
		const float4 bound = ObjectRow(objectIndex, kObjectBoundRow);  // world centre, radius
		frustumRejected = phase == kPhaseOne ? MainFrustumRejected(objectIndex) :
		                                       (phase != kPhaseTwo && ((Latch.cullFlags & kCullParabolic) != 0 ? ParabolicRejected(bound.xyz, bound.w) : Culled(bound.xyz, bound.w)));
		// Gated by the caster's rooms and room frusta.
		if (!frustumRejected && phase == kPhaseSingle && Latch.strictContext != 0)
			frustumRejected = StrictGateRejects(Latch.strictGatesIndex, Push.objectGatesIndex, Latch.strictContext - 1, objectIndex, bound.xyz, bound.w + Latch.cullEye.w);
		if (frustumRejected) {
			count.InterlockedAdd(kCountCulledWord * 4, 1, scratch);
			if (phase == kPhaseOne && a_input.fadeRoot != 0xFFFFFFFFu && MemberResultStale(objectIndex))
				count.InterlockedAdd(kCountMemberStaleWord * 4, 1, scratch);
		} else if (CullMode() >= 2 && Occluded(bound.xyz, bound.w)) {
			occlusionRejected = true;
			count.InterlockedAdd(kCountOccludedWord * 4, 1, scratch);
		}
	}
	// Frustum only, since occlusion does not stop the engine's OnVisible.
	bool fadeHidden = false;
	if (Push.frustumIndex != 0 && phase == kPhaseOne && !frustumRejected)
		fadeHidden = StampFrustum(a_input);
	// BSTreeNode::OnVisible draws nothing of a tree whose root is above the height limit.
	if (phase == kPhaseOne && !frustumRejected && (a_input.flags & kObjectHeightTest) != 0) {
		const float3 root = ObjectRow(objectIndex, kObjectFadeNodeRow).xyz;
		fadeHidden = fadeHidden || root.z - Latch.treeHeight.x > Latch.treeHeight.y;
	}
	// Phase 2 looks at it again. An object the list has no room for is drawn.
	if (phase == kPhaseOne && occlusionRejected && !fadeHidden && Push.retestsIndex != 0) {
		RWByteAddressBuffer retests = ResourceDescriptorHeap[Push.retestsIndex];
		RWByteAddressBuffer retestDispatch = ResourceDescriptorHeap[Push.retestDispatchIndex];
		uint retestBytes;
		retests.GetDimensions(retestBytes);
		occlusionRejected = RetestAppend(count, kCountRetestsWord * 4, retests, retestBytes / 4, retestDispatch, draw);
	}

	const bool draws = !frustumRejected && !occlusionRejected && !fadeHidden && drawable;

	// Phase 1 writes every candidate, so nothing stale reaches the colour segment.
	if (phase == kPhaseOne || phase == kPhaseTwo) {
		const uint decided = (frustumRejected || fadeHidden) ? kVisibilityRejectedFinal :
		                                                       (occlusionRejected ? (phase == kPhaseOne ? kVisibilityOccludedRetest : kVisibilityRejectedFinal) : kVisibilityVisible);
		visibility.Store(objectIndex * 4, (Latch.visibilityStamp << kVisibilityStampShift) | decided | (draws ? kVisibilityDepthDrawn : 0));
	}
	if (phase == kPhaseColour && draws) {
		if (publishedThisFrame)
			visibility.InterlockedOr(objectIndex * 4, kVisibilityColourDrawn, scratch);
		else
			visibility.Store(objectIndex * 4, (Latch.visibilityStamp << kVisibilityStampShift) | kVisibilityColourDrawn | kVisibilityUnpublished);
	}

	if (!draws)
		return;
	const uint pipeline = DrawPipeline(drawKey);  // for a shadow view, the draw's bucket
	// A shadow view's bucket is its pipeline map entry; with a slot map, the pipeline slot's entry.
	uint bucketKey = pipeline;
	if (Latch.bucketMapOffset != 0) {
		ByteAddressBuffer latch = ResourceDescriptorHeap[Push.latchIndex];
		bucketKey = latch.Load(Latch.bucketMapOffset + (rowsWord >> 16) * 4);
	}
	if (min(pipeline ^ kNoPipeline, bucketKey ^ kNoPipeline) == 0u)
		return;
	const bool foliageBucket = min(min(Latch.bucketMapOffset, FoliageRecordsIndex), bucketKey & kBucketFoliage) != 0;
	bucketKey &= ~kBucketFoliage;
	// Near blocks go to the twin, drawn into Terrain Blending's depth and the main depth, far blocks to the main depth only.
	if ((bucketKey & kBucketTerrainPair) != 0) {
		bucketKey &= ~kBucketTerrainPair;
		if (Latch.terrainNear.w > 0.0 && TerrainNearOf(ObjectRow(objectIndex, kObjectBoundRow)))
			bucketKey += 1;
	}
	const uint terrainGroup = phase == kPhaseColour && keyWord == 0 ? TerrainGroup(a_input.flags) : 0;
	uint2 bucket = uint2(0, 0);
	if (Latch.bucketTableOffset != 0) {
		ByteAddressBuffer latch = ResourceDescriptorHeap[Push.latchIndex];
		bucket = latch.Load2(Latch.bucketTableOffset + bucketKey * 8);
	}

	uint4 rows = RowsOf(rowsWord);
	// The key slot's vertex layout and caster technique, so one bucket draws casters of every layout.
	uint slotTechnique = 0;
	if (Latch.slotLayoutsOffset != 0) {
		ByteAddressBuffer latch = ResourceDescriptorHeap[Push.latchIndex];
		const uint4 entry = latch.Load4(Latch.slotLayoutsOffset + drawKey * 16);
		rows.xy = entry.xy;
		slotTechnique = entry.z;
	}

	const uint ranges = a_input.ranges;
	const bool chain = (ranges & kRangeChain) != 0;
	const bool lodSkin = (ranges & kRangeLod) != 0;
	bool lodCopy = false;
	uint lodLevel = 3;
	if (lodSkin)
		lodLevel = LodLevel(a_input.fadeRoot, keyWord == 0, lodCopy);
	// A face shape's positions are the whole shape's, so every range shares the second stream.
	const uint streamIndex = a_input.streamIndex;
	const uint4 stream = streamIndex != kNoStream ? VertexWords(GeometryAt(geometries, streamIndex)) : uint4(0, 0, 0, 0);
	uint nextGeometry = a_input.geometryIndex;
	// 1024 is far past any object's LOD chain. A stale or cyclic one would walk 16383 links per input, long enough to lose the device.
	const uint links = chain ? min(ranges & kRangeChainCount, 1024u) : (lodCopy ? 2u : 1u);
	// Dropped before any bucket slot is taken, so a bucket has no hole.
	uint casterFirst = 0, casterSpan = 0;
	if (CasterRowsIndex != 0) {
		if (Latch.bucketTableOffset == 0)
			return;
		ByteAddressBuffer casterFirsts = ResourceDescriptorHeap[CasterFirstsIndex];
		casterFirst = casterFirsts.Load(objectIndex * 4);
		if (casterFirst == 0xFFFFFFFFu)
			return;  // no caster rows left
		casterSpan = CasterSpan(ranges);
		casterFirst += casterSpan * ((keyWord >= 2 && keys.y != 0xFFFFFFFFu ? 1u : 0u) + (keyWord == 3 && keys.z != 0xFFFFFFFFu ? 1u : 0u));
	}
	// Taken in the depth phases, and found again by the colour segment.
	uint foliageFirst = kFoliageNumbers;
	if (foliageBucket)
		foliageFirst = ReserveFoliage(count, geometries, objectIndex, links, a_input.geometryIndex, chain);
	[loop] for (uint link = 0; link < links && nextGeometry != kNoNextRange; ++link)
	{
		const uint geometryIndex = nextGeometry;
		const GeometryDraw geometry = GeometryAt(geometries, geometryIndex);
		if (chain)
			nextGeometry = geometry.nextRange;
		const uint4 indexBuffer = IndexWords(geometry);
		uint indexCount = geometry.indexCount;
		uint firstIndex = geometry.firstIndex;
		if (lodSkin) {
			// Link 0 draws the level, link 1 the cross-fade copy.
			const uint4 ends = uint4(0u, geometry.lodEnds, indexCount);
			const uint begin = link == 0 ? 0u : ends[lodLevel];
			indexCount = ends[min(lodLevel + link, 3u)] - begin;
			firstIndex += begin;
		}
		if (indexCount != 0) {
			const uint drawWord = lodSkin && link != 0 ? (objectWord | kObjectCrossfadeCopy) : objectWord;
			const uint4 vertexBuffer = VertexWords(geometry);

			const uint4 secondStream = streamIndex != kNoStream ? stream : vertexBuffer;
			uint slot;
			if (Latch.bucketTableOffset != 0) {
				// The slot is the instance the pulled vertex stage finds the sequence by.
				if (CasterRowsIndex != 0 && link >= casterSpan)
					continue;
				RWByteAddressBuffer bucketCounts = ResourceDescriptorHeap[BucketCountsIndex];
				bucketCounts.InterlockedAdd(BucketCountsBase + bucketKey * 4, 1, slot);
				if (slot < bucket.y) {
					uint drawn;
					count.InterlockedAdd((phase == kPhaseTwo ? kCountDrawnPhaseTwoWord : kCountDrawnWord) * 4, 1, drawn);
					if (CasterRowsIndex != 0) {
						const uint casterRow = casterFirst + link;
						RWByteAddressBuffer casterRows = ResourceDescriptorHeap[CasterRowsIndex];
						StoreCasterRow(casterRows, casterRow, slotTechnique, rows, drawWord, vertexBuffer, secondStream);
						StoreShadowDraw(sequences, bucket.x + slot, casterRow, indexCount, firstIndex, geometryIndex);
					} else {
						StoreShadowSequence(sequences, bucket.x + slot, slot, rows, drawWord, vertexBuffer, secondStream, indexBuffer, indexCount,
							firstIndex, geometryIndex);
						// A foliage draw's number plus one, 0 for one drawn as triangles.
						sequences.Store((bucket.x + slot) * kSequenceStride, foliageFirst < kFoliageNumbers ? foliageFirst + link + 1 : slotTechnique);
					}
				}
			} else if (terrainGroup != 0) {
				uint bucket, countWord;
				uint2 range;
				if (!PlainBucketOf(kTerrainSection, drawKey, bucket, range, countWord)) {
					count.InterlockedAdd(kCountUnplannedWord * 4, 1, scratch);
					return;
				}
				uint taken;
				if (!TakePlainSlot(countWord, range.y, kCountBucketOverflowWord * 4, taken))
					return;
				StoreShadowSequence(sequences, range.x + taken, taken, rows, drawWord, vertexBuffer, secondStream, indexBuffer, indexCount, firstIndex,
					geometryIndex);
			} else {
				uint bucket, countWord;
				uint2 range;
				if (!PlainBucketOf(kMainSection, drawKey, bucket, range, countWord)) {
					count.InterlockedAdd(kCountUnplannedWord * 4, 1, scratch);
					return;
				}
				const bool foliage = min(FoliageRecordsIndex, range.y & kPlainBucketFoliage) != 0;
				range.y &= ~kPlainBucketFoliage;
				if (foliage) {
					const uint number = FoliageNumber(count, objectIndex, link);
					if (number < kFoliageNumbers) {
						// Lit from its IDs, by this record. Its words from kFoliageRecordObject on are the depth phases'.
						RWByteAddressBuffer records = ResourceDescriptorHeap[FoliageRecordsIndex];
						StoreCasterRow(records, number, 0, rows, drawWord, vertexBuffer, secondStream);
						records.Store(number * kFoliageRecordStride + kFoliageRecordBucket, bucket + 1);
						count.InterlockedAdd(kCountDrawnWord * 4, 1, scratch);
						continue;
					}
				}
				uint taken;
				if (!TakePlainSlot(countWord, range.y, kCountBucketOverflowWord * 4, taken))
					return;
				count.InterlockedAdd(kCountDrawnWord * 4, 1, scratch);
				StoreShadowSequence(sequences, range.x + taken, taken, rows, drawWord, vertexBuffer, secondStream, indexBuffer, indexCount, firstIndex,
					geometryIndex);
			}
		}
	}
}

// Whether the views being built draw this input. Only its mask is read, since most inputs of a view end here.
bool ViewsTake(ByteAddressBuffer a_inputs, uint a_draw)
{
	return (a_inputs.Load<DrawInput>(a_draw * sizeof(DrawInput)).view.mask & Latch.viewBits) >= min(Latch.viewBits, 1u);
}

[numthreads(64, 1, 1)] void main(uint3 dispatchID : SV_DispatchThreadID) {
	LoadLatch();
	FoliageRecordsIndex = Push.foliageRecordsIndex;
	FoliageNumbersIndex = Push.foliageNumbersIndex;
	uint draw = dispatchID.x;
	if (CullPhase() == kPhaseTwo && Push.retestsIndex != 0) {
		RWByteAddressBuffer retestCount = ResourceDescriptorHeap[CountIndex];
		ByteAddressBuffer retests = ResourceDescriptorHeap[Push.retestsIndex];
		uint retestBytes;
		retests.GetDimensions(retestBytes);
		if (draw >= min(retestCount.Load(kCountRetestsWord * 4), retestBytes / 4))
			return;
		draw = retests.Load(draw * 4);
	}
	if (draw >= Latch.drawCount)
		return;

	ByteAddressBuffer inputs = ResourceDescriptorHeap[Latch.inputsIndex];
	if (ViewsTake(inputs, draw)) {
		BuildInput(draw, inputs.Load<DrawInput>(draw * sizeof(DrawInput)));
	} else if (Push.frustumIndex != 0 && CullPhase() == kPhaseOne) {
		const DrawInput input = inputs.Load<DrawInput>(draw * sizeof(DrawInput));
		if ((input.view.mask & kStampOnlyViews) != 0 && (CullMode() == 0 || !MainFrustumRejected(input.objectIndex)))
			StampFrustum(input);
	}
}

	// A thread per input reads it once and tests it against each face's latch in turn, appending to that face's buckets. The latches follow
	// each other from Push.latchOffset, and the bucket counts are face-major in one buffer. Face 0's latch holds the dispatch for every face;
	// a face not drawn has a drawCount of 0.
	[numthreads(64, 1, 1)] void ViewFaces(uint3 dispatchID : SV_DispatchThreadID)
{
	LoadLatch();
	const uint draw = dispatchID.x;
	ByteAddressBuffer inputs = ResourceDescriptorHeap[Latch.inputsIndex];
	DrawInput input = (DrawInput)0;
	bool loaded = false;
	[loop] for (uint face = 0; face < Push.faceCount; ++face)
	{
		if (face != 0) {
			LoadViewLatch(Push.latchOffset + face * sizeof(BuildDrawsLatch));
		}
		BucketCountsBase = face * Push.faceBucketStride * 4;
		if (draw >= Latch.drawCount)
			continue;
		if (!loaded) {
			input = inputs.Load<DrawInput>(draw * sizeof(DrawInput));
			loaded = true;
		}
		if ((input.view.mask & Latch.viewBits) < min(Latch.viewBits, 1u))
			continue;
		BuildInput(draw, input);
	}
}

void LoadShadowView(ShadowBuildView a_view)
{
	SequencesIndex = a_view.drawArgsIndex;
	CountIndex = a_view.countIndex;
	BucketCountsIndex = a_view.bucketCountsIndex;
	BucketCountsBase = 0;
	CasterRowsIndex = a_view.casterRowsIndex;
	CasterFirstsIndex = a_view.casterFirstsIndex;
	LoadViewLatch(Push.latchOffset + a_view.latchAt);
}

// A thread per input and view. y is the views' table row, so a group shares its view.
[numthreads(64, 1, 1)] void ShadowViews(uint3 dispatchID : SV_DispatchThreadID) {
	if (dispatchID.y >= Push.countIndex)
		return;
	StructuredBuffer<ShadowBuildView> views = ResourceDescriptorHeap[Push.sequencesIndex];
	LoadShadowView(views[dispatchID.y]);
	const uint draw = dispatchID.x;
	if (draw >= Latch.drawCount)
		return;
	ByteAddressBuffer inputs = ResourceDescriptorHeap[Latch.inputsIndex];
	if (ViewsTake(inputs, draw))
		BuildInput(draw, inputs.Load<DrawInput>(draw * sizeof(DrawInput)));
}

	// Before the shadow epoch's culling. Each caster gets consecutive rows, one per draw per view family it has a key in. An object past the
	// rows gets none and its views count it.
	[numthreads(64, 1, 1)] void ShadowCasterRows(uint3 dispatchID : SV_DispatchThreadID)
{
	ByteAddressBuffer latch = ResourceDescriptorHeap[Push.latchIndex];
	const uint2 list = latch.Load2(Push.latchOffset);
	if (dispatchID.x >= list.y)
		return;
	ByteAddressBuffer inputs = ResourceDescriptorHeap[list.x];
	const DrawInput input = inputs.Load<DrawInput>(dispatchID.x * sizeof(DrawInput));
	const uint3 keys = uint3(input.view.shadowKey, input.view.occlusionKey[0], input.view.occlusionKey[1]);
	const uint families = (keys.x != 0xFFFFFFFFu ? 1u : 0u) + (keys.y != 0xFFFFFFFFu ? 1u : 0u) + (keys.z != 0xFFFFFFFFu ? 1u : 0u);
	if (families == 0)
		return;
	const uint rows = families * CasterSpan(input.ranges);
	RWByteAddressBuffer used = ResourceDescriptorHeap[Push.countIndex];
	uint first;
	used.InterlockedAdd(0, rows, first);
	RWByteAddressBuffer firsts = ResourceDescriptorHeap[Push.sequencesIndex];
	firsts.Store(input.objectIndex * 4, first + rows <= Push.casterRowCapacity ? first : 0xFFFFFFFFu);
}
