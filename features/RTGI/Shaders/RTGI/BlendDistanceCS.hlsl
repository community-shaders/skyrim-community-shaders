#include "Common/SharedData.hlsli"
#include "RTGI/Common.hlsli"

StructuredBuffer<uint2> TraceList : register(t0);
StructuredBuffer<uint2> Rays : register(t1);
StructuredBuffer<uint2> PreviousRays : register(t2);
StructuredBuffer<uint> ProbeInfo : register(t3);
RWTexture2D<float4> DistanceRW : register(u0);  // Distance and its square in cells, the share of the sky in sight
RWTexture2D<float4> DistanceSumRW : register(u1);
RWTexture2D<float4> RadianceRW : register(u2);  // Light of what lies there, but for the sky, and one over its distance
RWTexture2D<float4> RadianceSumRW : register(u3);

groupshared float4 GroupDistance[RTGI::DISTANCE_TILE * RTGI::DISTANCE_TILE];
groupshared float4 GroupRadiance[RTGI::DISTANCE_TILE * RTGI::DISTANCE_TILE];

namespace RTGI
{
	static const float FARTHEST = 2.6;  // Cells: farther than any point that asks

	// A back face counts as nearer than it is, so that the visibility test turns away what lies behind it
	float Reach(float range)
	{
		return range < 0.0 ? -0.2 * range : range;
	}

	void Add(float4 ray, float weight, float spacing, inout float4 distances, inout float4 radiance)
	{
		bool sky = ray.w >= 0.99 * MAX_RAY_DISTANCE && !(SharedData::InInterior || SharedData::HideSky);
		float range = min(Reach(ray.w) / spacing, FARTHEST);
		distances += weight * float4(range, range * range, sky ? 1.0 : 0.0, 1.0);
		if (!sky)
			radiance += weight * float4(ray.w > 0.0 ? ray.rgb : 0.0, REACH_SCALE / max(abs(ray.w), 1.0));
	}

	void Blend(uint entry, uint2 local, uint index)
	{
		uint item = TraceList[entry].x, cycle = TraceList[entry].y;
		uint probe = item & 0xFFFFFF, slice = item >> 24;
		bool full = entry < FullCount;
		uint2 texel = ProbeTile(probe) * DISTANCE_TILE + local;
		uint cascade;
		ProbeStorage(probe, cascade);
		float spacing = CascadeOrigin[cascade].w;

		int2 inner = int2(local) - 1;
		bool inside = all(inner >= 0) && all(inner < int(DISTANCE_TEXELS));
		float4 distances = 0.0, radiance = 0.0;
		if (inside) {
			float3 texelDirection = OctDecode((float2(inner) + 0.5) / float(DISTANCE_TEXELS) * 2.0 - 1.0);
			float4 rotation = CycleRotation(cycle), lastRotation = CycleRotation(cycle - 1);
			float4 distanceSum = 0.0, radianceSum = 0.0, distanceLess = 0.0, radianceLess = 0.0;
			if (!full) {
				distanceSum = DistanceSumRW[texel];
				radianceSum = RadianceSumRW[texel];
			}
			uint count = full ? RAYS_PER_PROBE : SliceRays;
			[loop] for (uint j = 0; j < count; j++)
			{
				uint ray = EntryRay(entry, slice, j);
				float weight = pow(max(dot(texelDirection, RayDirection(ray, rotation)), 0.0), DistanceSharpness);
				Add(UnpackRay(Rays[probe * RAYS_PER_PROBE + ray]), weight, spacing, distanceSum, radianceSum);
				if (!full) {
					float4 before = UnpackRay(PreviousRays[(entry - FullCount) * SliceRays + j]);
					if (before.w != 0.0) {
						weight = pow(max(dot(texelDirection, RayDirection(ray, lastRotation)), 0.0), DistanceSharpness);
						Add(before, weight, spacing, distanceLess, radianceLess);
					}
				}
			}
			distanceSum = max(distanceSum - distanceLess, 0.0);
			radianceSum = max(radianceSum - radianceLess, 0.0);
			DistanceSumRW[texel] = distanceSum;
			RadianceSumRW[texel] = radianceSum;
			if (distanceSum.w > 1e-5) {
				distances = float4(distanceSum.xyz / distanceSum.w, 0.0);
				radiance = radianceSum / distanceSum.w;
			} else {
				distances = float4(FARTHEST, FARTHEST * FARTHEST, 0.0, 0.0);
			}
			if (!full) {
				float hysteresis = ProbeHysteresis(ProbeInfo[probe]);
				distances = lerp(distances, DistanceRW[texel], hysteresis);
				radiance = lerp(radiance, RadianceRW[texel], hysteresis);
			}
			distances = StoreHalf(distances, texel, uint2(item, cycle));
			radiance = StoreHalf(radiance, texel, uint2(item, cycle));
		}
		GroupDistance[index] = distances;
		GroupRadiance[index] = radiance;
		GroupMemoryBarrierWithGroupSync();
		if (!inside) {
			uint2 source = BorderSource(int2(local), int(DISTANCE_TEXELS));
			distances = GroupDistance[source.y * DISTANCE_TILE + source.x];
			radiance = GroupRadiance[source.y * DISTANCE_TILE + source.x];
		}
		DistanceRW[texel] = distances;
		RadianceRW[texel] = radiance;
	}
}

[numthreads(RTGI::DISTANCE_TILE, RTGI::DISTANCE_TILE, 1)] void main(uint3 groupID : SV_GroupID, uint3 local : SV_GroupThreadID, uint index : SV_GroupIndex) {
	RTGI::Blend(groupID.x, local.xy, index);
}
