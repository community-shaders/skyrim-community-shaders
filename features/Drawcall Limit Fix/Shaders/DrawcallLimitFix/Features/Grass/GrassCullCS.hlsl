// Culls grass instances for the main camera in the depth segment's two phases.
// Phase 1 runs a thread per instance slot: Grass Optimizations' tests, then last frame's HZB. Phase 2 tests what that hid against the rebuilt
// HZB and appends after phase 1's draws. Visible instances go to their tier's range (draw slot bucket * 3 + tier) and to GrassLightingCS's list.
#include "Common/LinearDispatch.hlsli"
#include "DrawcallLimitFix/Features/Grass/GrassLayout.hlsli"
#include "ORGModuleServices/HzbTest.hlsli"
#include "SceneRenderer/BuildDrawsLatch.hlsli"

// With Grass Collision only, which ships the include.
#ifdef GRASS_WIND
#	include "GrassCollision/GrassWind.hlsli"
#endif

// Must match GrassCullConstants (Features/Grass/GrassTables.h).
cbuffer GrassCullConstants : register(b0)
{
	uint DrawIndex;       // ByteAddressBuffer: GrassInstances::DrawRow
	uint InstancesIndex;  // ByteAddressBuffer: GrassInstances::Instance per instance slot
	uint OwnersIndex;     // ByteAddressBuffer: the shape slot per instance slot (Owner)
	uint ShapesIndex;     // ByteAddressBuffer: GrassInstances::ShapeRow per shape slot
	uint BucketsIndex;    // ByteAddressBuffer: GrassInstances::BucketRow per bucket slot
	uint FrameIndex;      // RWByteAddressBuffer: GrassInstances::InstanceFrame per instance slot
	uint VisibleIndex;    // RWByteAddressBuffer: the visible entries, then the retest list
	uint DrawsIndex;      // RWByteAddressBuffer, the draws buffer
	uint LatchIndex;      // ByteAddressBuffer, the depth segment's BuildDrawsLatch
	uint LatchOffset;
	uint Phase;          // 1 or 2
	uint RetestOffset;   // bytes to the retest list's first entry
	uint HzbIndex;       // Texture2D<float>, 0 when there is no HZB
	uint HzbSizePacked;  // mip 0: width in the low 16 bits, height in the high 16
	uint HzbMips;
	uint LightIndex;  // RWByteAddressBuffer: the light table, the visible instances' slots first
}

#ifdef GRASS_WIND
float GustSample(uint a_index)
{
	ByteAddressBuffer draw = ResourceDescriptorHeap[DrawIndex];
	return asfloat(draw.Load(kRowGustTable + a_index * 4));
}
#endif

static const float kPi = 3.1415926535897932;
static const float kTau = 6.2831853071795864;

// As Grass Optimizations, the sphere must lie behind the occluder by a_depthBias of the occluder's view depth.
bool Occluded(BuildDrawsLatch a_latch, float3 a_centre, float a_radius, uint a_cullFlags, float a_depthBias)
{
	const uint hzbState = (a_cullFlags & kCullOcclusion) != 0 ? (a_latch.cullFlags & 0xFu) : 0u;
	if (hzbState < 2)
		return false;
	HzbView view;
	view.ViewProj = RowsMatrix(a_latch.viewProj);
	view.Eye = a_latch.cullEye.xyz;
	view.Index = HzbIndex;
	view.BaseSize = HzbUnpackSize(HzbSizePacked);
	view.Mips = HzbMips;
	view.UvScale = HzbUnpackUvScale(a_latch.hzbUvScalePacked);
	const HzbResult hzb = HzbTest(view, a_centre, a_radius);
	if (!hzb.Sampled)
		return false;
	// Perspective depth is k + c / w, with k and c from the projection's z and w rows.
	const float4 rowZ = a_latch.viewProj[2], rowW = a_latch.viewProj[3];
	const float wLengthSq = dot(rowW.xyz, rowW.xyz);
	const float k = wLengthSq > 1e-12 ? dot(rowZ.xyz, rowW.xyz) / wLengthSq : 0.0;
	const float c = rowZ.w - k * rowW.w;
	const float occluderW = c / (hzb.Farthest - k);
	// An invalid occluder W occludes nothing.
	const float occluderDepth = occluderW > 0.0 ? occluderW : 3.402823466e+38;
	const precise float3 centre = a_centre - view.Eye;
	const float nearestW = dot(rowW.xyz, centre) + rowW.w - a_radius * sqrt(wLengthSq);
	return nearestW > occluderDepth * (1.0 + a_depthBias);
}

// Common/Random.hlsli's, seeded by the global instance slot so it is stable while the shape lives.
uint2 Pcg2d(uint2 v)
{
	v = v * 1664525u + 1013904223u;
	v.x += v.y * 1664525u;
	v.y += v.x * 1664525u;
	v = v ^ (v >> 16u);
	v.x += v.y * 1664525u;
	v.y += v.x * 1664525u;
	v = v ^ (v >> 16u);
	return v;
}

float RandFloat(uint a_bits)
{
	return asfloat((a_bits & 0x007FFFFFu) | 0x3F800000u) - 1.0;
}

// Grass Optimizations'.
float WindScalar(float a_basis, float a_timer)
{
	const float a = 0.4 * (a_basis + a_timer);
	float sa, ca;
	sincos(a, sa, ca);
	const float t3 = 0.2 * cos(kPi * ca);
	const float t1 = sin(kPi * sa);
	const float t2 = sin(kTau * sa);
	return (t1 + t2) * 0.3 + t3;
}

float2 Halfs(uint a_word)
{
	return float2(f16tof32(a_word & 0xFFFF), f16tof32(a_word >> 16));
}

#ifdef GRASS_WIND
// The storm waves repeat every 200 pi of their timer (GrassWind.hlsli). Wrapped to +/-100 pi, where sin is precise.
float2 StormTimers(float2 a_timers)
{
	const float wrap = 200.0 * kPi;
	return a_timers - wrap * round(a_timers / wrap);
}

void SetGrassWind(WindConstants a_wind)
{
	Gust = a_wind.gust;
	Flutter = a_wind.flutter;
	FlutterPhase = a_wind.flutterPhase;
	FlutterPrevPhase = a_wind.flutterPrevPhase;
	FrontParams = float3(a_wind.frontDir, a_wind.frontSecondsPerUnit);
	RippleScale = a_wind.rippleScale;
	StormWave = a_wind.stormWave;
	StormVariation = a_wind.stormVariation;
	GustPrevSeconds = a_wind.gustPrevSeconds;
}
#endif

// Only the fields that a caller reads are loaded, at the call. So most instances are rejected before the load of what only the rest need.
DrawRow Draw()
{
	ByteAddressBuffer draw = ResourceDescriptorHeap[DrawIndex];
	return draw.Load<DrawRow>(0);
}

// False for a free slot. Its owner word can be an old one or undefined memory.
bool Owner(uint a_index, out ShapeRow a_shape)
{
	a_shape = (ShapeRow)0;
	ByteAddressBuffer owners = ResourceDescriptorHeap[OwnersIndex];
	const uint slot = owners.Load(a_index * 4);
	if (slot >= Draw().shapeSlots)
		return false;
	ByteAddressBuffer shapes = ResourceDescriptorHeap[ShapesIndex];
	a_shape = shapes.Load<ShapeRow>(slot * sizeof(ShapeRow));
	return a_index - a_shape.firstInstance < a_shape.count;
}

BucketRow BucketAt(uint a_bucket)
{
	ByteAddressBuffer buckets = ResourceDescriptorHeap[BucketsIndex];
	return buckets.Load<BucketRow>(a_bucket * sizeof(BucketEntry));
}
// A bucket's word for one tier, by the offset of the first tier's.
uint TierWord(uint a_bucket, uint a_offset, uint a_tier)
{
	ByteAddressBuffer buckets = ResourceDescriptorHeap[BucketsIndex];
	return buckets.Load(a_bucket * sizeof(BucketEntry) + a_offset + a_tier * 4);
}

// How far wind and Grass Collision can bend a blade out of its model bound.
static const float kBendMargin = 128.0;

// The model bound, turned by the instance's rotation, grown by its scale variance and padded for bending.
void Bound(uint4 a_raw0, uint4 a_raw1, float3 a_world, float3 a_boundCenter, float a_modelRadius, out float3 a_centre, out float a_radius)
{
	const float sizeVariance = f16tof32(a_raw1.z >> 16);
	const float3 rot0 = float3(Halfs(a_raw0.z), f16tof32(a_raw0.w & 0xFFFF));
	const float3 rot1 = float3(Halfs(a_raw1.x), f16tof32(a_raw1.y & 0xFFFF));
	const float3 rot2 = float3(f16tof32(a_raw1.z & 0xFFFF), f16tof32(a_raw0.w >> 16), f16tof32(a_raw1.y >> 16));
	const float3 centre = a_boundCenter * (1.0 + max(sizeVariance, 0.0));
	a_centre = a_world + float3(dot(rot0, centre), dot(rot1, centre), dot(rot2, centre));
	a_radius = a_modelRadius * (1.0 + max(sizeVariance, 0.0)) + length(a_boundCenter) * abs(sizeVariance) + kBendMargin;
}

// About the tier's canopy middle on the instance's up axis, without the frustum's padding.
void OcclusionSphere(uint4 a_raw0, uint4 a_raw1, float3 a_world, uint a_bucket, uint a_tier, float a_tightness, out float3 a_centre, out float a_radius)
{
	const float sizeVariance = f16tof32(a_raw1.z >> 16);
	// The rotation's z column: rows (h4, h5, h6), (h8, h9, h10) and (h12, h7, h11).
	const float3 up = float3(f16tof32(a_raw0.w & 0xFFFF), f16tof32(a_raw1.y & 0xFFFF), f16tof32(a_raw1.y >> 16));
	const float canopyMid = 0.5 * abs(asfloat(TierWord(a_bucket, kBucketCanopyHeight, a_tier)));
	a_centre = a_world + canopyMid * (1.0 + sizeVariance) * up;
	a_radius = BucketAt(a_bucket).occlusionRadius * max(1.0, abs(1.0 + sizeVariance)) * a_tightness;
}

// Tiers 0 and 1 grow up from their base, tier 2 down from the end it shares with tier 1. Nothing is stored past the bucket's range, and
// GrassArgsCS clamps the count to it.
void Append(RWByteAddressBuffer a_draws, uint a_index, uint a_bucket, uint a_tier, uint a_counter)
{
	RWByteAddressBuffer visible = ResourceDescriptorHeap[VisibleIndex];
	const uint slot = a_bucket * kTiers + a_tier;
	uint at, number;
	a_draws.InterlockedAdd(kCountsOffset + slot * 4, 1u, at);
	if (at >= BucketAt(a_bucket).instanceCount)
		return;
	a_draws.InterlockedAdd(a_counter, 1u, number);
	// Phase 2's numbers follow phase 1's, whose count is final by then.
	if (a_counter == kPhaseTwoInstances)
		number += a_draws.Load(kPhaseOneInstances);
	RWByteAddressBuffer frames = ResourceDescriptorHeap[FrameIndex];
	frames.Store(a_index * sizeof(InstanceFrame) + kFrameLight, number);
	if (number < kLitInstances) {
		RWByteAddressBuffer light = ResourceDescriptorHeap[LightIndex];
		light.Store(number * 4, a_index);
	}
	const uint base = TierWord(a_bucket, kBucketVisibleBase, a_tier);
	visible.Store((a_tier == 2 ? base - 1 - at : base + at) * 4, a_index);
}

void Retest(uint a_id, RWByteAddressBuffer a_draws, CullRow a_cull)
{
	RWByteAddressBuffer visible = ResourceDescriptorHeap[VisibleIndex];
	if (a_id >= a_draws.Load(kRetests))
		return;
	const uint index = visible.Load(RetestOffset + a_id * 4);
	ShapeRow shape;
	if (!Owner(index, shape))
		return;
	ByteAddressBuffer instances = ResourceDescriptorHeap[InstancesIndex];
	RWByteAddressBuffer frames = ResourceDescriptorHeap[FrameIndex];
	const uint4 raw0 = instances.Load4(index * kInstanceBytes);
	const uint4 raw1 = instances.Load4(index * kInstanceBytes + 16);
	const float3 world = shape.origin + float3(Halfs(raw0.x), f16tof32(raw0.y & 0xFFFF));
	const uint tier = (frames.Load<InstanceFrame>(index * sizeof(InstanceFrame)).fadeFlags >> 16) & kFrameTierMask;
	float3 centre;
	float radius;
	OcclusionSphere(raw0, raw1, world, shape.bucket, tier, a_cull.occlusionTightness, centre, radius);
	if (Occluded(BuildDrawsLatchAt(LatchIndex, LatchOffset), centre, radius, a_cull.flags, a_cull.occlusionDepthBias))
		return;
	Append(a_draws, index, shape.bucket, tier, kPhaseTwoInstances);
}

// How far an instance's size has gone from the full mesh to the middle one (x) and the far one (y), 0 to 1. A missing tier stays 0. Without
// a middle mesh, the swap from full to far spreads down to half its starting size, which hides the larger change.
float2 TierWeights(CullRow a_cull, float a_projPx, uint a_bucketFlags)
{
	const float halfBand = a_cull.lodBandPx * 0.5;
	const float bandRcp = 1.0 / max(a_cull.lodBandPx, 1e-4);
	const bool hasMid = (a_cull.flags & kCullMidLod) != 0 && (a_bucketFlags & kBucketTierOne) != 0;
	const bool hasFar = (a_cull.flags & kCullFarLod) != 0 && (a_bucketFlags & kBucketTierTwo) != 0;
	const float farStart = a_cull.farLodPx + halfBand;
	const float farRcp = hasMid ? bandRcp : min(bandRcp, 2.0 / max(farStart, 1e-4));
	return float2(hasMid ? saturate((a_cull.midLodPx + halfBand - a_projPx) * bandRcp) : 0.0, hasFar ? saturate((farStart - a_projPx) * farRcp) : 0.0);
}

// CollisionUpdateCS judges a tile by the displacement of instances up to this reach. Larger ones always count.
static const float kCollisionTileMaxReach = 256.0;
// GrassCollision.hlsli's TEXTURE_SIZE and WORLD_SIZE.
static const int kCollisionCells = 512;
static const float kCollisionUnits = 4096.0;
// Whether Grass Collision can displace an instance at a_viewXY, relative to the eye.
bool InActiveCollisionTile(float2 a_viewXY, float a_reach)
{
	const uint maskIndex = Draw().collisionMaskIndex;
	if (maskIndex >= 0xFFFFFFFFu)
		return true;
	if (a_reach > kCollisionTileMaxReach)
		return true;
	// The vertex stage samples near the root: a vertex's own offset counts 5%, and the filter takes the cells around it.
	const float2 cell = ((a_viewXY - Draw().collisionOffset) / kCollisionUnits + 0.5) * kCollisionCells;
	int2 low = int2(floor(cell - 3.5)), high = int2(floor(cell + 3.5));
	if (any(high < 0) || any(low >= kCollisionCells))
		return false;
	low = clamp(low, 0, kCollisionCells - 1);
	high = clamp(high, 0, kCollisionCells - 1);
	// At most two tiles wide, and the texture wraps at its array origin.
	const uint2 origin = Draw().collisionOrigin;
	const uint2 tileLow = ((uint2(low) + origin) & uint(kCollisionCells - 1)) >> 3, tileHigh = ((uint2(high) + origin) & uint(kCollisionCells - 1)) >> 3;
	Texture2D<unorm float> mask = ResourceDescriptorHeap[maskIndex];
	return max(max(mask.Load(int3(tileLow, 0)), mask.Load(int3(tileHigh, 0))),
			   max(mask.Load(int3(tileHigh.x, tileLow.y, 0)), mask.Load(int3(tileLow.x, tileHigh.y, 0)))) > 0.0;
}

[numthreads(64, 1, 1)] void main(uint3 a_thread : SV_DispatchThreadID) {
	const uint index = LinearThread(a_thread.xy, 64);
	RWByteAddressBuffer draws = ResourceDescriptorHeap[DrawsIndex];
	const CullRow cull = Draw().cull;
	if (Phase == 2) {
		Retest(index, draws, cull);
		return;
	}
	ShapeRow shape;
	if (index >= Draw().instanceSlots || !Owner(index, shape))
		return;
	if (BucketAt(shape.bucket).instanceCount == 0)
		return;  // not drawable yet, no mesh or texture

	ByteAddressBuffer instances = ResourceDescriptorHeap[InstancesIndex];
	const uint4 raw0 = instances.Load4(index * kInstanceBytes);
	const uint4 raw1 = instances.Load4(index * kInstanceBytes + 16);
	const float2 localXY = Halfs(raw0.x);
	const float3 local = float3(localXY, f16tof32(raw0.y & 0xFFFF));
	const float3 world = shape.origin + local;
	const BuildDrawsLatch latch = BuildDrawsLatchAt(LatchIndex, LatchOffset);
	const float3 eye = latch.cullEye.xyz;
	// The eye from the origin first, which skips the absolute position's rounding.
	const float3 dv = (shape.origin - eye) + local;
	const float distSq = dot(dv, dv);
	const float dist = sqrt(distSq);

	float3 centre;
	float radius;
	const float3 boundCenter = BucketAt(shape.bucket).boundCenter;
	const float modelRadius = BucketAt(shape.bucket).modelRadius;
	Bound(raw0, raw1, world, boundCenter, modelRadius, centre, radius);
	const float4x4 viewProj = RowsMatrix(latch.viewProj);
	if (distSq > cull.maxDistSq)
		return;
	if (!LatchInView(latch, centre, radius))
		return;

	// By camera depth, so it stays consistent across the view.
	const float sizeVariance = f16tof32(raw1.z >> 16);
	const float instanceRadius = modelRadius * (1.0 + max(sizeVariance, 0.0));
	const precise float3 worldRelative = world - eye;
	const float4 clip = mul(viewProj, float4(worldRelative, 1.0));
	const float projPx = (instanceRadius * length(viewProj[3].xyz) / max(clip.w, 1e-4)) * cull.projScale;

	// Both tier transitions dither by one value. A costlier mesh is drawn less far and must be larger, ramped in past the bias's start
	// distance. The cost follows the transitions, so the density doesn't jump where an instance changes its tier.
	const uint2 rand = Pcg2d(uint2(index, 0u));
	const BucketRow bucket = BucketAt(shape.bucket);
	const float2 weights = TierWeights(cull, projPx, bucket.flags);
	const float dither = RandFloat(rand.y);
	const uint tier = dither < weights.y ? 2 : (dither < weights.x ? 1 : 0);
	const float2 lodCost = bucket.lodMeshCost;
	const float meshCost = lerp(lerp(bucket.minPixelScale, lodCost.x, weights.x), lodCost.y, weights.y);
	const float distScale = lerp(lerp(bucket.distScale, rcp(lodCost.x), weights.x), rcp(lodCost.y), weights.y);
	const float costRamp = saturate((dist - cull.costBiasStart) / max(cull.costBiasStart, 1e-4));
	const float effCostBias = cull.costBias * costRamp;
	const float dScale = lerp(1.0, distScale, effCostBias);
	const float effMaxDistSq = cull.maxDistSq * dScale * dScale;
	if (distSq > effMaxDistSq)
		return;

	// The fade band scales with the density, so fewer fading instances are kept.
	const float pxScale = lerp(1.0, meshCost, effCostBias);
	float lodFade = 1.0;
	const float effFullPx = cull.fullDetailPx * pxScale;
	// The minimum density is reached at a two-pixel radius, before the mesh cost bias.
	const float minDensityPx = 2.0 * pxScale;
	if (projPx < effFullPx) {
		const float t = saturate((effFullPx - projPx) / max(effFullPx - minDensityPx, 1e-4));
		const float keep = lerp(1.0, cull.minKeep, t);
		const float h = RandFloat(rand.x);
		const float cutoff = keep * (1.0 + cull.fadeBand);
		if (h > cutoff)
			return;
		lodFade = saturate((cutoff - h) / max(keep * cull.fadeBand, 1e-4));
	}

	// The cost-biased distance's edge, the engine's distance fade, and the spawn fade-in.
	float distFade = 1.0 - saturate((length(clip.xyz) - cull.alphaParam1) / cull.alphaParam2);
	if (cull.edgeFadeFraction > 0.0) {
		const float edge = cull.alphaParam2 * abs(dScale);
		const float fadeRange = edge * cull.edgeFadeFraction;
		distFade = min(distFade, 1.0 - saturate((dist - (edge - fadeRange)) / max(fadeRange, 1e-4)));
	}
	const DrawRow draw = Draw();
	const float spawnFade = draw.fadeInTimeRcp > 0.0 ? saturate((draw.fadeNow - shape.spawnStart) * draw.fadeInTimeRcp) : 1.0;
	const float fade = distFade * spawnFade * lodFade;
	// Drops a fade that the alpha test discards everywhere, too, at the vertex stage's unorm16 precision.
	const float storedFade = round(saturate(fade) * 65535.0) / 65535.0;
	if (fade <= cull.invisibleFadeCull || storedFade < bucket.alphaRef - 1e-3)
		return;

	// Written before the occlusion test, since phase 2 reads the tier.
	const float basis = (localXY.x + localXY.y) * -0.0078125;
	uint flags = tier;
	if (distSq < cull.collisionDistSq) {
		const float reach = (length(boundCenter) + modelRadius) * max(1.0, abs(1.0 + sizeVariance));
		flags |= InActiveCollisionTile(dv.xy, reach) ? kFrameCollision : 0u;
	}
	flags |= (cull.simpleShadingPx > 0.0 && projPx < cull.simpleShadingPx) || (bucket.flags & (kBucketNoMaps << tier)) != 0 ? kFrameSimpleShading : 0u;
	RWByteAddressBuffer frames = ResourceDescriptorHeap[FrameIndex];
	float2 wave = float2(WindScalar(basis, draw.timeBase * bucket.wavePeriod), WindScalar(basis, draw.prevTimeBase * bucket.wavePeriod));
	// Still ground cover gets no wind, and underwater grass keeps the engine's wave.
	if (bucket.flags & kBucketWindStill)
		wave = 0.0;
#ifdef GRASS_WIND
	else if ((bucket.flags & kBucketUnderwater) == 0 && Draw().wind.enabled != 0) {
		const WindRow windRow = Draw().wind;
		SetGrassWind(windRow.constants);
		wave = ApplyGrassWind(wave, localXY, world.xy, dv.xy, StormTimers((float2(draw.timeBase, draw.prevTimeBase) + windRow.stormTime) * bucket.wavePeriod));
	}
#endif
	const uint wind = f32tof16(wave.x) | (f32tof16(wave.y) << 16);
	frames.Store2(index * sizeof(InstanceFrame), uint2(wind, uint(saturate(fade) * 65535.0 + 0.5) | (flags << 16)));

	float3 occlusionCentre;
	float occlusionRadius;
	OcclusionSphere(raw0, raw1, world, shape.bucket, tier, cull.occlusionTightness, occlusionCentre, occlusionRadius);
	if (Occluded(latch, occlusionCentre, occlusionRadius, cull.flags, cull.occlusionDepthBias)) {
		RWByteAddressBuffer visible = ResourceDescriptorHeap[VisibleIndex];
		uint at;
		draws.InterlockedAdd(kRetests, 1u, at);
		visible.Store(RetestOffset + at * 4, index);
		return;
	}
	Append(draws, index, shape.bucket, tier, kPhaseOneInstances);
}
