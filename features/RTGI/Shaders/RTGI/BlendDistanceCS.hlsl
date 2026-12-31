#include "RTGI/Common.hlsli"

StructuredBuffer<uint> TraceList : register(t0);
StructuredBuffer<uint2> Rays : register(t1);
StructuredBuffer<uint> ProbeInfo : register(t2);
StructuredBuffer<float> ProbeAge : register(t3);  // Seconds since the last update
RWTexture2D<float2> DistanceRW : register(u0);    // Mean distance and mean squared distance, in cells

groupshared float2 GroupTexels[RTGI::DISTANCE_TILE * RTGI::DISTANCE_TILE];
groupshared float4 GroupRays[RTGI::RAYS_PER_PROBE];  // Direction and distance in cells

namespace RTGI
{
	static const uint THREADS = DISTANCE_TILE * DISTANCE_TILE;
	static const float SHARPNESS = 50.0;  // Exponent of the cosine that weighs a ray for a texel
	static const float FARTHEST = 2.6;    // Cells. Beyond the distance of any gather position

	// Back faces are stored nearer than they are, so that the visibility test rejects what lies behind them
	float Reach(float range)
	{
		return range < 0.0 ? -0.2 * range : range;
	}

	void Blend(uint entry, uint2 local, uint index)
	{
		uint probe = ListedProbe(TraceList[entry]), count = RayCount(TraceList[0]), info = ProbeInfo[probe];
		uint2 texel = ProbeTile(probe) * DISTANCE_TILE + local;
		if (index >= FirstLight(count) && index < count)
			GroupRays[index] = float4(RayDirection(index, count), min(Reach(UnpackRay(Rays[entry * count + index]).w) / GridSpacing(ProbeGrid(info)), FARTHEST));
		GroupMemoryBarrierWithGroupSync();

		int2 inner = int2(local) - 1;
		bool inside = all(inner >= 0) && all(inner < int(DISTANCE_TEXELS));
		float2 value = 0.0;
		[branch] if (inside)
		{
			float3 texelDirection = OctDecode((float2(inner) + 0.5) / float(DISTANCE_TEXELS) * 2.0 - 1.0);
			float3 sum = 0.0;
			[loop] for (uint i = FirstLight(count); i < count; i++)
			{
				float4 ray = GroupRays[i];
				sum += pow(max(dot(texelDirection, ray.xyz), 0.0), SHARPNESS) * float3(ray.w, ray.w * ray.w, 1.0);
			}
			value = sum.z > 1e-5 ? sum.xy / sum.z : float2(FARTHEST, FARTHEST * FARTHEST);
			// Only about four rays reach a texel, and what surrounds a probe rarely changes. Therefore the history is longer than
			// that of the light and has a lower limit for probes with long pauses, or their visibility would change at every
			// update
			static const float LONGER = 5.0, LEAST_KEPT = 0.8;
			value = lerp(value, DistanceRW[texel], History(info, Hysteresis, ProbeAge[probe] / LONGER, LEAST_KEPT));
		}
		GroupTexels[index] = value;
		GroupMemoryBarrierWithGroupSync();
		if (!inside) {
			uint2 source = BorderSource(int2(local), int(DISTANCE_TEXELS));
			value = GroupTexels[source.y * DISTANCE_TILE + source.x];
		}
		if (entry < MOST_RAYS / count && !(info & PROBE_INACTIVE) && !(TraceList[entry] & LISTED_FINE))
			DistanceRW[texel] = value;
	}
}

// Averages the distances of a probe's rays around each texel's direction, for the visibility test of the gather pass
[numthreads(RTGI::DISTANCE_TILE, RTGI::DISTANCE_TILE, 1)] void main(uint3 groupID : SV_GroupID, uint3 local : SV_GroupThreadID, uint index : SV_GroupIndex) {
	RTGI::Blend(groupID.x, local.xy, index);
}
