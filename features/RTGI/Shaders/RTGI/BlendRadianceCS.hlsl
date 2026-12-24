#include "RTGI/Resources.hlsli"
#include "Common/SharedData.hlsli"
#include "RTGI/Common.hlsli"

ORG_HEADER_SRV(StructuredBuffer<uint2>, TraceList, 0)
ORG_HEADER_SRV(StructuredBuffer<uint2>, Rays, 1)
ORG_HEADER_SRV(StructuredBuffer<uint2>, PreviousRays, 2)
ORG_HEADER_SRV(StructuredBuffer<uint>, ProbeInfo, 3)
ORG_HEADER_UAV(RWTexture2D<float4>, RadianceRW, 0)  // Light of what lies there, but for the sky, and the share of the sky in sight
ORG_HEADER_UAV(RWTexture2D<float4>, RadianceSumRW, 1)
ORG_HEADER_UAV(RWTexture2D<float>, WeightSumRW, 2)  // The weights a texel gets add up to about 1 at most: no sum outgrows a half float

groupshared float4 GroupRadiance[RTGI::RADIANCE_TILE * RTGI::RADIANCE_TILE];
groupshared float4 GroupLight[RTGI::RAYS_PER_PROBE];
groupshared float4 GroupTowards[RTGI::RAYS_PER_PROBE];  // w: 1 a new ray, -1 one it replaces, 0 none
groupshared uint GroupMore;                             // Rays a new probe did not have yet

// A ray reaches only the few texels that look its way. All others are left alone: most of the cost would be in
// reading and writing those
namespace RTGI
{
	static const float LEAST_WEIGHT = 1e-3;  // Of a ray that counts
	static const float LEAST_POWER = log(LEAST_WEIGHT);
	static const float REACH = -LEAST_POWER / (2.0 * RADIANCE_SHARPNESS);  // The share of the texels a ray reaches

	static const float WIDE = 1.0 / 16.0;  // How sharply a new probe's few rays fill in for those it lacks, as a share

	static const uint RECOUNT = 64;  // Updates of a probe between two that count its sums anew, for what rounding has added up

	float4 LightAndSky(float4 ray)
	{
		bool sky = ray.w >= 0.99 * MAX_RAY_DISTANCE && !(SharedData::InInterior || SharedData::HideSky);
		return sky ? float4(0.0, 0.0, 0.0, 1.0) : float4(ray.w > 0.0 ? ray.rgb : 0.0, 0.0);
	}

	void Blend(uint entry, uint2 local, uint index)
	{
		uint item = TraceList[entry].x, cycle = TraceList[entry].y;
		uint probe = item & 0xFFFFFF, slice = item >> 24;
		bool full = entry < FullCount;
		uint2 texel = ProbeTile(probe) * RADIANCE_TILE + local;

		// A slice, and the rays it replaces, are never more than half of all rays
		bool anew = full || Hash(probe ^ Hash(cycle * SliceStride + slice)) % RECOUNT == 0;
		uint count = anew && !full ? RAYS_PER_PROBE : EntryRayCount(entry), rays = anew ? count : 2 * count;
		if (index == 0)
			GroupMore = 0;
		GroupMemoryBarrierWithGroupSync();
		if (index < rays) {
			bool old = index >= count;
			uint ray = anew && !full ? index : EntryRay(entry, slice, old ? index - count : index);
			bool before = old || (!full && ray % SliceStride > slice);  // Of the cycle before this one
			float4 light = UnpackRay(old ? PreviousRays[(entry - FullCount) * SliceRays + index - count] : Rays[probe * RAYS_PER_PROBE + ray]);
			GroupLight[index] = LightAndSky(light);
			GroupTowards[index] = float4(RayDirection(ray, CycleRotation(before ? cycle - 1 : cycle)), light.w != 0.0 ? (old ? -1.0 : 1.0) : 0.0);
			if (old && light.w == 0.0)
				InterlockedOr(GroupMore, 1);
		}
		GroupMemoryBarrierWithGroupSync();

		int2 inner = int2(local) - 1;
		bool inside = all(inner >= 0) && all(inner < int(RADIANCE_TEXELS));
		float4 radiance = -1.0;  // Nothing to store
		if (inside) {
			float3 texelDirection = OctDecode((float2(inner) + 0.5) / float(RADIANCE_TEXELS) * 2.0 - 1.0);
			float4 change = 0.0;
			float weightChange = 0.0;
			float4 wide = 0.0;
			float wideWeight = 0.0;
			bool reached = anew;
			[loop] for (uint j = 0; j < rays; j++)
			{
				float4 towards = GroupTowards[j];
				float power = RADIANCE_SHARPNESS * (dot(texelDirection, towards.xyz) - 1.0);
				[branch] if (full)
				{
					float weight = towards.w * exp(WIDE * power);
					wide += weight * GroupLight[j];
					wideWeight += weight;
				}
				[branch] if (power > LEAST_POWER)
				{
					float weight = towards.w * exp(power);
					change += weight * GroupLight[j];
					weightChange += weight;
					reached = true;
				}
			}
			[branch] if (reached)
			{
				float4 sum = max((anew ? 0.0 : RadianceSumRW[texel]) + change, 0.0);
				float weights = max((anew ? 0.0 : WeightSumRW[texel]) + weightChange, 0.0);
				RadianceSumRW[texel] = StoreHalf(sum, texel.yx, uint2(item, cycle));
				WeightSumRW[texel] = StoreHalf(weights, texel.yx + 77, uint2(item, cycle)).x;
				// Where no ray looks yet, what was there stays. A new probe has the light from about there
				bool seen = weights > 1e-4;
				radiance = seen ? sum / weights : wide / max(wideWeight, 1e-30);
				// It moves as far as in all the updates since a slice last reached it
				if (!full && (GroupMore == 0 || !seen))
					radiance = lerp(radiance, RadianceRW[texel], seen ? pow(saturate(ProbeHysteresis(ProbeInfo[probe])), anew ? 1.0 : 1.0 / (1.0 - exp(-REACH * float(rays)))) : 1.0);
				radiance = StoreHalf(radiance, texel, uint2(item, cycle));
			}
		}
		GroupRadiance[index] = radiance;
		GroupMemoryBarrierWithGroupSync();
		if (!inside) {
			uint2 source = BorderSource(int2(local), int(RADIANCE_TEXELS));
			radiance = GroupRadiance[source.y * RADIANCE_TILE + source.x];
		}
		if (radiance.w >= 0.0)
			RadianceRW[texel] = radiance;
	}
}

[numthreads(RTGI::RADIANCE_TILE, RTGI::RADIANCE_TILE, 1)] void main(uint3 groupID : SV_GroupID, uint3 local : SV_GroupThreadID, uint index : SV_GroupIndex) {
	RTGI::Blend(groupID.x, local.xy, index);
}
