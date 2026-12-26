#include "RTGI/Common.hlsli"

StructuredBuffer<uint2> TraceList : register(t0);
StructuredBuffer<uint2> Rays : register(t1);
StructuredBuffer<uint2> PreviousRays : register(t2);
StructuredBuffer<uint> ProbeInfo : register(t3);
RWTexture2D<float2> DistanceRW : register(u0);  // Mean distance and mean squared distance, in cells
RWTexture2D<float4> DistanceSumRW : register(u1);

groupshared float2 GroupEdge[4 * RTGI::DISTANCE_TEXELS];
groupshared float4 GroupRays[RTGI::FIRST_RAYS];  // Direction and distance in cells. New rays, then the ones they replace
groupshared uint GroupMore;                      // Set if a new probe's missing rays are being filled in

namespace RTGI
{
	static const uint THREADS = 128;      // Fewer than texels: groups mostly wait for memory, and small groups let more of them run at once
	static const float SHARPNESS = 50.0;  // Exponent of the cosine that weighs a ray for a texel
	static const float FARTHEST = 2.6;    // Cells. Beyond the distance of any gather position

	// Back faces are stored nearer than they are, so that the visibility test rejects what lies behind them
	float Reach(float range)
	{
		return range < 0.0 ? -0.2 * range : range;
	}

	float3 Weigh(float4 ray, float3 texelDirection)
	{
		return pow(max(dot(texelDirection, ray.xyz), 0.0), SHARPNESS) * float3(ray.w, ray.w * ray.w, 1.0);
	}

	void Blend(uint entry, uint thread)
	{
		uint item = TraceList[entry].x, cycle = TraceList[entry].y;
		uint probe = item & 0xFFFFFF, slice = item >> 24;
		bool full = entry < FullCount;
		uint2 corner = ProbeTile(probe) * DISTANCE_TILE;
		uint count = EntryRayCount(entry);

		if (thread == 0)
			GroupMore = 0;
		GroupMemoryBarrierWithGroupSync();
		[loop] for (uint index = thread; index < (full ? count : 2 * count); index += THREADS)
		{
			bool old = index >= count;
			uint j = old ? index - count : index, ray = EntryRay(entry, slice, j);
			float range = UnpackRay(old ? PreviousRays[(entry - FullCount) * SLICE_RAYS + j] : Rays[probe * RAYS_PER_PROBE + ray]).w;
			GroupRays[index] = float4(RayDirection(ray, CycleRotation(old ? cycle - 1 : cycle)), min(Reach(range) / ProbeSpacing(probe), FARTHEST));
			if (old && range == 0.0) {
				GroupRays[index] = 0.0;  // Weight 0
				InterlockedOr(GroupMore, 1);
			}
		}
		GroupMemoryBarrierWithGroupSync();

		[loop] for (uint i = thread; i < DISTANCE_TEXELS * DISTANCE_TEXELS; i += THREADS)
		{
			uint2 inner = uint2(i % DISTANCE_TEXELS, i / DISTANCE_TEXELS), place = inner + 1, texel = corner + place;
			float3 texelDirection = OctDecode((float2(inner) + 0.5) / float(DISTANCE_TEXELS) * 2.0 - 1.0);
			float3 sum = 0.0, less = 0.0;
			if (!full)
				sum = DistanceSumRW[texel].xyw;
			[loop] for (uint j = 0; j < count; j++)
			{
				sum += Weigh(GroupRays[j], texelDirection);
				if (!full)
					less += Weigh(GroupRays[count + j], texelDirection);
			}
			sum = max(sum - less, 0.0);
			DistanceSumRW[texel] = float4(sum.xy, 0.0, sum.z);
			float2 distances = sum.z > 1e-5 ? sum.xy / sum.z : float2(FARTHEST, FARTHEST * FARTHEST);
			if (!full && GroupMore == 0)
				distances = lerp(distances, DistanceRW[texel], ProbeHysteresis(ProbeInfo[probe]));
			distances = StoreHalf(float4(distances, 0.0, 0.0), texel, uint2(item, cycle)).xy;
			DistanceRW[texel] = distances;
			if (OnEdge(place, DISTANCE_TEXELS))
				GroupEdge[EdgePlace(place, DISTANCE_TEXELS)] = distances;
		}
		GroupMemoryBarrierWithGroupSync();
		[loop] for (uint k = thread; k < 4 * (DISTANCE_TILE - 1); k += THREADS)
		{
			uint2 local = BorderTexel(k, DISTANCE_TILE);
			DistanceRW[corner + local] = GroupEdge[EdgePlace(BorderSource(int2(local), int(DISTANCE_TEXELS)), DISTANCE_TEXELS)];
		}
	}
}

[numthreads(RTGI::THREADS, 1, 1)] void main(uint3 groupID : SV_GroupID, uint thread : SV_GroupIndex) {
	RTGI::Blend(groupID.x, thread);
}
