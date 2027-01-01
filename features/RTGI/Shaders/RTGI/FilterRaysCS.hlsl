#include "RTGI/Gather.hlsli"

StructuredBuffer<uint> RayGroups : register(t0);  // See ListProbe
StructuredBuffer<uint> KeptRays : register(t1);   // See PackKeptRay
RWStructuredBuffer<uint2> RaysRW : register(u0);

namespace RTGI
{
	// Whether a probe sees a place, given relative to it in cells
	bool Sees(uint probe, float3 towards)
	{
		float range = length(towards);
		return DistanceAtlas.SampleLevel(LinearClampSampler, AtlasUV(ProbeTile(probe), DISTANCE_TILE, DISTANCE_TEXELS, towards / range), 0).x >= range;
	}

	// The light of a ray, averaged with that of the same ray of the six probes around its own. They count as far as their ray has hit what this one
	// would see in almost the same direction, and if nothing is between the two rays
	float3 Filter(uint probe, uint ray, uint count, float4 light)
	{
		static const int3 STEPS[6] = { int3(-1, 0, 0), int3(1, 0, 0), int3(0, -1, 0), int3(0, 1, 0), int3(0, 0, -1), int3(0, 0, 1) };
		static const float WIDEST = 0.2;  // Radians between the ray and the way to the neighbour's hit
		static const float AHEAD = 1.25;  // Cells along the rays to the places that both probes have to see. DistanceAtlas ends at 2.6 cells
		uint info = ProbeInfo[probe], grid = ProbeGrid(info);
		int3 coord = UnpackCell(ProbeCell[probe]), base = GridBases[grid].xyz;
		float3 offset = UnpackOffset(ProbeOffset[probe], 1.0), direction = RayDirection(ray, count);
		float4 sum = float4(light.rgb, 1.0);
		[loop] for (uint i = 0; i < 6; i++)
		{
			int3 other = coord + STEPS[i];
			if (any(other < base) || any(other >= base + GRID_SIDE))
				continue;
			uint neighbour = FindProbe(other, grid), state = ProbeInfo[neighbour];
			// With light from this round or from before, unless that is outdated or from before the probe was moved, and with as many rays, or they would have other directions
			bool lit = state & PROBE_LISTED || ((state & PROBE_TRACED) && !(state & PROBE_RELIT) && (state >> PROBE_UPDATES_SHIFT & PROBE_UPDATES));
			if (!lit || (state & PROBE_INSIDE) || ((state ^ info) & PROBE_GROUPS << PROBE_GROUPS_SHIFT))
				continue;
			float4 kept = UnpackKeptRay(KeptRays[neighbour * KEPT_RAYS + ray - FirstLight(count)]);
			float3 away = float3(STEPS[i]) + UnpackOffset(ProbeOffset[neighbour], 1.0) - offset;
			// What the neighbour sees further away is taken as being as near as the hit of this ray, or it would count more the less it has to do with it
			float3 hit = away + direction * min(kept.w, light.w / GridSpacing(grid));
			float weight = kept.w > 0.0 ? saturate(1.0 - acos(min(dot(hit, direction) / length(hit), 1.0)) / WIDEST) : 0.0;
			[branch] if (weight > 0.0)
			{
				if (Sees(probe, away + AHEAD * direction) && Sees(neighbour, AHEAD * direction - away))
					sum += weight * float4(kept.rgb, 1.0);
			}
		}
		return sum.rgb / sum.w;
	}
}

// Averages the light of distant surfaces over neighbouring probes, which see it from almost the same side but each hit other parts of it. Otherwise
// small bright surfaces would count too much for one probe and too little for the next, and leave patches. Runs with the thread groups of TraceProbesCS
[numthreads(RTGI::RAY_GROUP, 1, 1)] void main(uint3 groupID : SV_GroupID, uint thread : SV_GroupIndex) {
	uint index = groupID.x * RTGI::RAY_GROUP + thread, listed = RayGroups[groupID.x];
	uint probe = RTGI::ListedProbe(listed), count = RTGI::RayCount(listed), ray = RTGI::ListedGroup(listed) * RTGI::RAY_GROUP + thread;
	float4 light = RTGI::UnpackRay(RaysRW[index]);
	[branch] if (ray >= RTGI::FirstLight(count) && light.w > 0.0 && !(RTGI::ProbeInfo[probe] & RTGI::PROBE_INSIDE))
		RaysRW[index]
			.x = RTGI::PackRadiance(RTGI::Filter(probe, ray, count, light));
}
