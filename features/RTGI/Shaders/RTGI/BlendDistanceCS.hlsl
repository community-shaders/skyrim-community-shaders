#include "RTGI/Resources.hlsli"
#include "RTGI/Common.hlsli"

ORG_HEADER_SRV(StructuredBuffer<uint2>, TraceList, 0)
ORG_HEADER_SRV(StructuredBuffer<uint2>, Rays, 1)
ORG_HEADER_SRV(StructuredBuffer<uint2>, PreviousRays, 2)
ORG_HEADER_SRV(StructuredBuffer<uint>, ProbeInfo, 3)
ORG_HEADER_UAV(RWTexture2D<float2>, DistanceRW, 0)  // Distance and its square in cells
ORG_HEADER_UAV(RWTexture2D<float4>, DistanceSumRW, 1)

groupshared float2 GroupDistance[RTGI::DISTANCE_TILE * RTGI::DISTANCE_TILE];

namespace RTGI
{
	static const float FARTHEST = 2.6;  // Cells: farther than any point that asks

	// A back face counts as nearer than it is, so that the visibility test turns away what lies behind it
	float Reach(float range)
	{
		return range < 0.0 ? -0.2 * range : range;
	}

	void Add(float4 ray, float weight, float spacing, inout float4 distances)
	{
		float range = min(Reach(ray.w) / spacing, FARTHEST);
		distances += weight * float4(range, range * range, 0.0, 1.0);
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
		float2 distances = 0.0;
		if (inside) {
			float3 texelDirection = OctDecode((float2(inner) + 0.5) / float(DISTANCE_TEXELS) * 2.0 - 1.0);
			float4 rotation = CycleRotation(cycle), lastRotation = CycleRotation(cycle - 1);
			float4 sum = 0.0, less = 0.0;
			if (!full)
				sum = DistanceSumRW[texel];
			uint count = EntryRayCount(entry);
			bool more = false;  // Rays a new probe did not have yet
			[loop] for (uint j = 0; j < count; j++)
			{
				uint ray = EntryRay(entry, slice, j);
				float weight = pow(max(dot(texelDirection, RayDirection(ray, rotation)), 0.0), DistanceSharpness);
				Add(UnpackRay(Rays[probe * RAYS_PER_PROBE + ray]), weight, spacing, sum);
				if (!full) {
					float4 before = UnpackRay(PreviousRays[(entry - FullCount) * SliceRays + j]);
					if (before.w != 0.0) {
						weight = pow(max(dot(texelDirection, RayDirection(ray, lastRotation)), 0.0), DistanceSharpness);
						Add(before, weight, spacing, less);
					} else {
						more = true;
					}
				}
			}
			sum = max(sum - less, 0.0);
			DistanceSumRW[texel] = sum;
			distances = sum.w > 1e-5 ? sum.xy / sum.w : float2(FARTHEST, FARTHEST * FARTHEST);
			if (!full && !more)
				distances = lerp(distances, DistanceRW[texel], ProbeHysteresis(ProbeInfo[probe]));
			distances = StoreHalf(float4(distances, 0.0, 0.0), texel, uint2(item, cycle)).xy;
		}
		GroupDistance[index] = distances;
		GroupMemoryBarrierWithGroupSync();
		if (!inside) {
			uint2 source = BorderSource(int2(local), int(DISTANCE_TEXELS));
			distances = GroupDistance[source.y * DISTANCE_TILE + source.x];
		}
		DistanceRW[texel] = distances;
	}
}

[numthreads(RTGI::DISTANCE_TILE, RTGI::DISTANCE_TILE, 1)] void main(uint3 groupID : SV_GroupID, uint3 local : SV_GroupThreadID, uint index : SV_GroupIndex) {
	RTGI::Blend(groupID.x, local.xy, index);
}
