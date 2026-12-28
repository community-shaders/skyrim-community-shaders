#define GRASS_INSTANCE_LIGHTING
#define PHYSSKY_CACHED_DIRLIGHT_TR
#define SKYLIGHTING_SETTINGS_REGISTER b7
#include "Common/GrassInstance.hlsli"
#include "Common/Random.hlsli"
#ifdef GRASS_COLLISION
#	include "GrassCollision/GrassWind.hlsli"
#endif

cbuffer CullParams : register(b0)
{
	float4 FrustumPlanes[6];

	// Retain the main projection when shadow passes replace PerFrame.
	float4 CameraViewProj[4];
	float4 CameraPos;

	float _pad0;
	float FullDetailPixelSize;
	float LODMinKeep;
	float LODFadeBand;

	float MeshCostBias;
	float ProjScale;
	float MaxDistSq;
	uint EdgeFadeEnabled;

	float AlphaParam1;
	float AlphaParam2;  // Base grass render distance.
	float FadeNow;
	float FadeInTimeRcp;

	float InvisibleFadeCull;
	float SimpleShadingPixelSize;
	float CollisionDistSq;
	float MidLODPixelSize;

	float MeshLODBandPx;
	float HiZEnabled;
	float2 HiZSize;

	float ProjectionWLength;
	float HiZMipCount;
	// Separation behind an occluder as a fraction of its view depth.
	float OcclusionDepthBias;
	float CostBiasStartDist;

	float FarLODPixelSize;
	float EdgeFadeFraction;
	// Values below 1 shrink the occlusion sphere for more aggressive culling.
	float OcclusionTightness;
	// Perspective depth is NDCDepthAtInfinity + NDCDepthNumerator / w.
	float NDCDepthAtInfinity;

	float NDCDepthNumerator;
	float3 _pad3;
};

// Matches CullBucketEntry in GrassOptimizations.h.
struct CullBucket
{
	uint GroupCount;
	uint GroupBase;
	uint SliceTableOffset;
	uint SliceCount;

	uint OutputCount;
	uint OutputOffset;
	uint ArgsOffset;

	float BoundExtent;
	float ModelRadius;
	float OcclusionRadius;

	float DistScale;
	float MinPixelScale;
	float MidLODMeshCost;
	float FarLODMeshCost;
	float MidLODEnabled;
	float FarLODEnabled;

	float3 CanopyHeights;
	float ComplexThreshold;
	// Lowest alpha threshold among depth-writing draws.
	float AlphaTestRef;

	float WavePeriod;
	float TimeBase;
	float PrevTimeBase;
	// Storm wave time now and last frame, wrapped on the CPU (kStormTimerWrap in GrassCollision.h).
	float StormTimer;
	float StormPrevTimer;

	// Buckets are sorted by DispatchStart for lookup.
	uint DispatchStart;
	// GrassWindClass in GrassMeshLibrary.h.
	uint WindClass;
};

static const uint WindClassNormal = 0;
static const uint WindClassStill = 1;
StructuredBuffer<CullBucket> Buckets : register(t4);

cbuffer DispatchParams : register(b1)
{
	uint BucketCount;
	uint DispatchGroupCount;
	uint DispatchRowWidth;
	uint _dispatchPad;
};

groupshared uint SharedActiveGroup;
groupshared CullBucket SharedBucket;
groupshared GrassInstance::CullGroup SharedGroup;

ByteAddressBuffer Instances : register(t0);
StructuredBuffer<GrassInstance::CullGroup> Groups : register(t1);
Texture2D<float> HiZ : register(t2);
// x and y are the run's first source and dispatch group indices.
StructuredBuffer<uint2> SliceTable : register(t3);

#ifdef GRASS_COLLISION
cbuffer CollisionCullParams : register(b3)
{
	float2 CollisionPosOffset;
	uint2 CollisionArrayOrigin;
	int2 CollisionValidMargin;
	float CollisionTimeDelta;
	uint CollisionBoundingBoxCount;
	float CollisionCameraHeightDelta;
	float3 _collisionPad;
};

Texture2D<unorm float> CollisionTileMask : register(t5);

// RECOVERED_GAP in CollisionUpdateCS is tuned for instances up to this size.
static const float CollisionTileMaxReach = 256.0;

bool HasActiveCollisionTile(float2 viewXY, float reach)
{
	if (reach > CollisionTileMaxReach)
		return true;

	const float2 cellF = ((viewXY - CollisionPosOffset) / 4096.0 + 0.5) * 512.0;
	int2 cellLo = (int2)floor(cellF - 3.5);
	int2 cellHi = (int2)floor(cellF + 3.5);
	if (any(cellHi < 0) || any(cellLo >= 512))
		return false;

	cellLo = clamp(cellLo, 0, 511);
	cellHi = clamp(cellHi, 0, 511);
	const uint2 tileLo = ((uint2(cellLo) + CollisionArrayOrigin) & 511u) >> 3;
	const uint2 tileHi = ((uint2(cellHi) + CollisionArrayOrigin) & 511u) >> 3;

	if (all(tileLo == tileHi))
		return CollisionTileMask.Load(int3(tileLo, 0)) > 0.0;

	const float active = max(
		max(CollisionTileMask.Load(int3(tileLo.x, tileLo.y, 0)), CollisionTileMask.Load(int3(tileHi.x, tileLo.y, 0))),
		max(CollisionTileMask.Load(int3(tileLo.x, tileHi.y, 0)), CollisionTileMask.Load(int3(tileHi.x, tileHi.y, 0))));

	return active > 0.0;
}
#endif

static const uint TierCount = 3;
static const uint DrawGroupCount = TierCount * 2;
static const uint ArgsStride = 20;

// Each draw group's DrawIndexedInstanced arguments store the instance count at byte offset 4.
RWByteAddressBuffer Args : register(u0);
// Records and skylighting SH per LOD tier.
RWByteAddressBuffer Compacted[TierCount] : register(u1);
RWByteAddressBuffer CompactedLighting[TierCount] : register(u4);
static const uint DrawGroupCulled = DrawGroupCount;

// Reserve output once per occupied draw group to reduce global atomics.
groupshared uint LocalDrawGroupCount[DrawGroupCount];
groupshared uint LocalDrawGroupBase[DrawGroupCount];

float4 ProjectDirection(float3 v)
{
	return float4(dot(CameraViewProj[0].xyz, v), dot(CameraViewProj[1].xyz, v), dot(CameraViewProj[2].xyz, v), dot(CameraViewProj[3].xyz, v));
}

// Invalid clip W must not occlude grass.
float HiZViewDepth(float ndcDepth)
{
	const float w = NDCDepthNumerator / (ndcDepth - NDCDepthAtInfinity);
	return w > 0.0 ? w : 3.402823466e+38;
}

bool OccludedSphere(float4 clipC, float radius)
{
	const float minW = clipC.w - radius * ProjectionWLength;

	// Keep camera-plane intersections visible. [branch] causes fxc X4000 here.
	if (minW <= 1e-4)
		return false;

	const float3 ndc = clipC.xyz / clipC.w;
	// Bound projected extents using the projection gradient and nearest positive W.
	const float gradientX = length(CameraViewProj[0].xyz - ndc.x * CameraViewProj[3].xyz);
	const float gradientY = length(CameraViewProj[1].xyz - ndc.y * CameraViewProj[3].xyz);
	const float gradientZ = length(CameraViewProj[2].xyz - ndc.z * CameraViewProj[3].xyz);

	const float3 extent = (radius / minW) * float3(gradientX, gradientY, gradientZ);
	const float3 ndcLo = ndc - extent - 1e-5;
	const float3 ndcHi = ndc + extent + 1e-5;

	[branch] if (ndcLo.z <= 0.0) return false;

	const float2 tcLo = saturate(float2(ndcLo.x, -ndcHi.y) * 0.5 + 0.5) * HiZSize;
	const float2 tcHi = saturate(float2(ndcHi.x, -ndcLo.y) * 0.5 + 0.5) * HiZSize;

	// This mip covers the footprint with at most 2x2 texels.
	const float wantLevel = ceil(log2(max(max(tcHi.x - tcLo.x, tcHi.y - tcLo.y), 1.0)));

	[branch] if (wantLevel > HiZMipCount - 1.0) return false;

	const float scale = exp2(wantLevel);
	const int level = (int)wantLevel;
	const int2 dimL = max(int2(ceil(HiZSize / scale)), int2(1, 1));
	const int2 lo = clamp(int2(floor(tcLo / scale)), int2(0, 0), dimL - 1);
	const int2 hi = clamp(int2(floor(tcHi / scale)), int2(0, 0), dimL - 1);
	const float tileMax = max(max(HiZ.Load(int3(lo, level)), HiZ.Load(int3(hi.x, lo.y, level))),
		max(HiZ.Load(int3(lo.x, hi.y, level)), HiZ.Load(int3(hi, level))));

	// View-space bias stays proportional to occluder depth.
	if (minW > HiZViewDepth(tileMax) * (1.0 + OcclusionDepthBias))
		return true;

	// Refining by two mips covers at most 5x5 texels and requires a negative inverse-depth coefficient.
	[branch] if (wantLevel < 2.0 || NDCDepthNumerator >= 0.0) return false;

	// Compare in NDC to avoid a division for each texel.
	const float ndcLimit = NDCDepthAtInfinity + NDCDepthNumerator * (1.0 + OcclusionDepthBias) / minW;
	const int fineLevel = level - 2;
	const float fineScale = scale * 0.25;

	const int2 dimF = max(int2(ceil(HiZSize / fineScale)), int2(1, 1));
	const int2 fineLo = clamp(int2(floor(tcLo / fineScale)), int2(0, 0), dimF - 1);
	const int2 fineHi = clamp(int2(floor(tcHi / fineScale)), int2(0, 0), dimF - 1);

	[loop] for (int y = fineLo.y; y <= fineHi.y; ++y)
	{
		[loop] for (int x = fineLo.x; x <= fineHi.x; ++x)
		{
			if (HiZ.Load(int3(x, y, fineLevel)) >= ndcLimit)
				return false;
		}
	}

	return true;
}

uint CullInstance(CullBucket bucket, uint idx, GrassInstance::CullGroup group, out float3 worldPos, out float4 rotation, out float sizeVariance, out float2 wind, out float fade, out uint flags, out float3 up, out float3 canopyOffset)
{
	worldPos = 0.0;
	rotation = float4(0.0, 0.0, 0.0, 1.0);
	wind = 0.0;
	fade = 0.0;
	flags = 0;
	up = float3(0.0, 0.0, 1.0);
	canopyOffset = 0.0;

	const uint4 packed = Instances.Load4(idx * GrassInstance::Stride);
	float3 localPos;
	GrassInstance::DecodePosScale(packed, localPos, sizeVariance);

	const float3 world = localPos + group.Origin;

	const float3 dv = world - CameraPos.xyz;
	const float distSq = dot(dv, dv);
	if (distSq > MaxDistSq)
		return DrawGroupCulled;

	// Frustum bounds include the mesh offset, scaling and deformation.
	const float boundsRadius = bucket.BoundExtent * max(1.0, abs(1.0 + sizeVariance)) + 128.0;

	[unroll] for (uint p = 0; p < 6; ++p)
	{
		if (dot(FrustumPlanes[p].xyz, world) - FrustumPlanes[p].w < -boundsRadius)
			return DrawGroupCulled;
	}

	const float dist = sqrt(distSq);

	// Conservatively bound the vertex shader's size variation.
	const float instanceRadius = bucket.ModelRadius * (1.0 + max(sizeVariance, 0.0));

	// Use view depth to keep projected size consistent across the image.
	const float clipW = dot(CameraViewProj[3].xyz, dv) + CameraViewProj[3].w;
	const float projPx = (instanceRadius * ProjectionWLength / max(clipW, 1e-4)) * ProjScale;

	// Seed from world position so compaction cannot change density or LOD choices.
	const uint2 rand = Random::pcg2d(asuint(world.xy) ^ asuint(world.z));

	const float h = Random::BitsToFloat(rand.y);
	const float halfBand = MeshLODBandPx * 0.5;
	const float bandRcp = 1.0 / max(MeshLODBandPx, 1e-4);

	const bool hasMidLOD = bucket.MidLODEnabled > 0.5;
	const float midWeight = hasMidLOD ? saturate((MidLODPixelSize + halfBand - projPx) * bandRcp) : 0.0;

	// Without a middle mesh, spread the swap from full to far down to half its starting size to hide the larger change.
	const float farStartPx = FarLODPixelSize + halfBand;
	const float farBandRcp = hasMidLOD ? bandRcp : min(bandRcp, 2.0 / max(farStartPx, 1e-4));
	const float farWeight = bucket.FarLODEnabled > 0.5 ? saturate((farStartPx - projPx) * farBandRcp) : 0.0;

	const uint tier = h < farWeight ? 2 : (h < midWeight ? 1 : 0);

	// Blend mesh cost by swap progress so density does not jump when an instance changes tier.
	const float meshCost = lerp(lerp(bucket.MinPixelScale, bucket.MidLODMeshCost, midWeight), bucket.FarLODMeshCost, farWeight);
	const float distScale = lerp(lerp(bucket.DistScale, rcp(bucket.MidLODMeshCost), midWeight), rcp(bucket.FarLODMeshCost), farWeight);
	const float costRamp = saturate((dist - CostBiasStartDist) / max(CostBiasStartDist, 1e-4));

	const float effCostBias = MeshCostBias * costRamp;
	const float dScale = lerp(1.0, distScale, effCostBias);
	const float effMaxDistSq = MaxDistSq * dScale * dScale;

	if (distSq > effMaxDistSq)
		return DrawGroupCulled;

	const float pxScale = lerp(1.0, meshCost, effCostBias);
	float lodFade = 1.0;
	const float effFullPx = FullDetailPixelSize * pxScale;
	// Reach minimum density at a two-pixel radius before mesh cost bias.
	const float minDensityPx = 2.0 * pxScale;

	if (projPx < effFullPx) {
		const float ratio = saturate((effFullPx - projPx) / max(effFullPx - minDensityPx, 1e-4));
		const float keep = lerp(1.0, LODMinKeep, ratio);
		const float densityRandom = Random::BitsToFloat(rand.x);

		// Scale the fade band with density to avoid retaining too many fading instances.
		const float cutoff = keep * (1.0 + LODFadeBand);
		if (densityRandom > cutoff)
			return DrawGroupCulled;

		lodFade = saturate((cutoff - densityRandom) / max(keep * LODFadeBand, 1e-4));
	}

	const float4 clip = float4(
		dot(CameraViewProj[0].xyz, dv) + CameraViewProj[0].w,
		dot(CameraViewProj[1].xyz, dv) + CameraViewProj[1].w,
		dot(CameraViewProj[2].xyz, dv) + CameraViewProj[2].w,
		clipW);

	float distFade = 1.0 - saturate((length(clip.xyz) - AlphaParam1) / AlphaParam2);
	const float spawnFade = saturate((FadeNow - group.FadeStart) * FadeInTimeRcp);

	[branch] if (EdgeFadeEnabled != 0 && EdgeFadeFraction > 0.0)
	{
		const float cutoff = AlphaParam2 * abs(dScale);
		const float fadeRange = cutoff * EdgeFadeFraction;
		const float fadeStart = cutoff - fadeRange;
		const float edgeFade = 1.0 - saturate((dist - fadeStart) / max(fadeRange, 1e-4));
		distFade = min(distFade, edgeFade);
	}

	fade = distFade * spawnFade * lodFade;
	if (fade <= InvisibleFadeCull)
		return DrawGroupCulled;

	// Match the vertex shader's packed fade and allow for interpolation rounding.
	const float storedFade = round(saturate(fade) * GrassInstance::RecordFadeMask) / GrassInstance::RecordFadeMask;
	if (storedFade < bucket.AlphaTestRef - 1e-3)
		return DrawGroupCulled;

	const float3 canopyHeights = bucket.CanopyHeights;
	const float canopyMid = 0.5 * abs(tier == 0 ? canopyHeights.x : (tier == 1 ? canopyHeights.y : canopyHeights.z));
	rotation = GrassInstance::DecodeQuaternion(packed.z, packed.w);
	up = GrassInstance::GetUpVector(rotation);
	canopyOffset = canopyMid * (1.0 + sizeVariance) * up;

	// Occlusion uses the canopy sphere without frustum deformation padding.
	[branch] if (HiZEnabled > 0.5)
	{
		const float occRadius = bucket.OcclusionRadius * max(1.0, abs(1.0 + sizeVariance));
		if (OccludedSphere(clip + ProjectDirection(canopyOffset), occRadius * OcclusionTightness))
			return DrawGroupCulled;
	}

	flags = tier << GrassInstance::FlagTierShift;
	if (distSq < CollisionDistSq
#ifdef GRASS_COLLISION
	    && HasActiveCollisionTile(dv.xy, bucket.BoundExtent * max(1.0, abs(1.0 + sizeVariance)))
#endif
	)
		flags |= GrassInstance::FlagCollision;

	uint drawGroup = tier;
	if (SimpleShadingPixelSize > 0.0 && projPx < SimpleShadingPixelSize) {
		flags |= GrassInstance::FlagSimpleShading;
		drawGroup += TierCount;
	}

	worldPos = world;

	// Still ground cover gets no wind. Underwater grass keeps the vanilla wave.
	[branch] if (bucket.WindClass != WindClassStill)
	{
		const float wavePeriod = bucket.WavePeriod;
		wind = float2(
			GrassInstance::WindScalar(localPos.xy, bucket.TimeBase * wavePeriod),
			GrassInstance::WindScalar(localPos.xy, bucket.PrevTimeBase * wavePeriod));
#ifdef GRASS_COLLISION
		[branch] if (bucket.WindClass == WindClassNormal)
			wind = ApplyGrassWind(wind, localPos.xy, world.xy, dv.xy, float2(bucket.StormTimer, bucket.StormPrevTimer));
#endif
	}

	return drawGroup;
}

/** @brief Lighting at mid canopy, shared by every vertex of the instance. */
GrassInstance::InstanceLighting GetInstanceLighting(float3 eyeRel, float3 up, bool simpleShading)
{
	GrassInstance::InstanceLighting lighting;
	lighting.sunAttenuation = GrassInstance::GetSunAttenuation(eyeRel, CameraPos.xyz, LinearSampler);
	lighting.skylightingSH = 0.0;
	lighting.skylightingShadowVisibility = 1.0;
#if defined(SKYLIGHTING)
	lighting.skylightingSH = GrassInstance::SampleSkylighting(eyeRel, up, lighting.skylightingShadowVisibility, simpleShading);
#endif
	return lighting;
}

// The versioned name must match GetCullCS, so a DLL with a different buffer layout cannot load this shader.
[numthreads(64, 1, 1)] void CullGrassV3(uint3 groupId : SV_GroupID, uint threadIdx : SV_GroupIndex) {
	if (threadIdx < DrawGroupCount)
		LocalDrawGroupCount[threadIdx] = 0;

	if (threadIdx == 0) {
		const uint dispatchIdx = groupId.y * DispatchRowWidth + groupId.x;
		bool activeGroup = dispatchIdx < DispatchGroupCount;
		uint bucketIdx = 0;
		uint groupIdx = 0;

		if (activeGroup) {
			uint first = 0;
			uint last = BucketCount - 1;

			[loop] while (first < last)
			{
				const uint mid = (first + last + 1) >> 1;
				if (Buckets[mid].DispatchStart <= dispatchIdx)
					first = mid;
				else
					last = mid - 1;
			}

			bucketIdx = first;
			groupIdx = dispatchIdx - Buckets[first].DispatchStart;
			activeGroup = groupIdx < Buckets[first].GroupCount;
		}

		GrassInstance::CullGroup group = (GrassInstance::CullGroup)0;
		CullBucket bucket = (CullBucket)0;

		if (activeGroup) {
			bucket = Buckets[bucketIdx];
			const uint tableOffset = bucket.SliceTableOffset;

			uint lo = 0;
			uint hi = bucket.SliceCount - 1;

			[loop] while (lo < hi)
			{
				const uint mid = (lo + hi + 1) >> 1;
				if (SliceTable[tableOffset + mid].y <= groupIdx)
					lo = mid;
				else
					hi = mid - 1;
			}

			const uint2 run = SliceTable[tableOffset + lo];
			const uint groupIndex = run.x + (groupIdx - run.y);
			group = Groups[bucket.GroupBase + groupIndex];
		}

		SharedActiveGroup = activeGroup ? 1u : 0u;
		SharedBucket = bucket;
		SharedGroup = group;
	}

	GroupMemoryBarrierWithGroupSync();

	const bool activeGroup = SharedActiveGroup != 0u;
	const CullBucket bucket = SharedBucket;
	const GrassInstance::CullGroup group = SharedGroup;

	uint drawGroup = DrawGroupCulled;
	float3 worldPos = 0.0;
	float4 rotation = float4(0.0, 0.0, 0.0, 1.0);
	float sizeVariance = 0.0;
	float2 wind = 0.0;
	float fade = 0.0;
	uint flags = 0;
	float3 up = float3(0.0, 0.0, 1.0);
	float3 canopyOffset = 0.0;

	if (activeGroup && threadIdx < group.Count)
		drawGroup = CullInstance(bucket, group.SourceStart + threadIdx, group, worldPos, rotation, sizeVariance, wind, fade, flags, up, canopyOffset);

	uint localSlot = 0;
	if (drawGroup != DrawGroupCulled)
		InterlockedAdd(LocalDrawGroupCount[drawGroup], 1, localSlot);

	GroupMemoryBarrierWithGroupSync();

	if (threadIdx < DrawGroupCount && LocalDrawGroupCount[threadIdx] != 0) {
		uint base;
		Args.InterlockedAdd(bucket.ArgsOffset + threadIdx * ArgsStride + 4, LocalDrawGroupCount[threadIdx], base);
		LocalDrawGroupBase[threadIdx] = base;
	}

	GroupMemoryBarrierWithGroupSync();

	if (drawGroup == DrawGroupCulled)
		return;

	const uint tier = drawGroup % TierCount;
	const uint drawGroupSlot = LocalDrawGroupBase[drawGroup] + localSlot;
	if (drawGroupSlot >= bucket.OutputCount)
		return;

	// Simple-shading records fill the range from the back.
	const uint slot = bucket.OutputOffset + (drawGroup < TierCount ? drawGroupSlot : bucket.OutputCount - 1 - drawGroupSlot);
	const uint byteOffset = slot * GrassInstance::RecordStride;
	const uint lightingOffset = slot * GrassInstance::LightingStride;
	const uint3 lighting = GrassInstance::PackLighting(GetInstanceLighting(worldPos + canopyOffset - CameraPos.xyz, up, drawGroup >= TierCount));

	const uint4 row0 = uint4(asuint(worldPos), GrassInstance::PackMeta(fade, flags, sizeVariance));
	const uint4 row1 = uint4(GrassInstance::PackRotation(rotation), GrassInstance::PackRecordHalf2(wind), lighting.x);

	// Shader Model 5.0 requires literal UAV array indices.
	[unroll] for (uint outTier = 0; outTier < TierCount; ++outTier)
	{
		if (tier == outTier) {
			Compacted[outTier].Store4(byteOffset, row0);
			Compacted[outTier].Store4(byteOffset + 16, row1);
#if defined(SKYLIGHTING)
			CompactedLighting[outTier].Store2(lightingOffset, lighting.yz);
#endif
		}
	}
}
