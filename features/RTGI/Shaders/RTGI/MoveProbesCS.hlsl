#include "RTGI/Placement.hlsli"

namespace RTGI
{
	static const uint THREADS = 32;
}

StructuredBuffer<uint> TraceList : register(t0);
StructuredBuffer<uint2> Rays : register(t1);
RWStructuredBuffer<uint> ProbeInfoRW : register(u0);
RWStructuredBuffer<uint> ProbeOffsetRW : register(u1);
RWStructuredBuffer<float> ProbeAgeRW : register(u2);  // Seconds since the last update

groupshared float2 GroupRain[RTGI::THREADS];  // Weight of a thread's rays towards the rain's origin that see the sky, and of all

namespace RTGI
{
	// Moves a probe out of geometry and away from surfaces
	void Move(uint probe, uint count)
	{
		uint info = ProbeInfoRW[probe];
		float spacing = GridSpacing(ProbeGrid(info));
		uint backfaces, traced;
		float3 offset = UnpackOffset(ProbeOffsetRW[probe], spacing), target = WantedOffset(PlacingRays(count), offset, spacing, backfaces, traced);
		bool inside = backfaces * 4 > traced;

		// A moved probe is traced again as soon as possible, without the history of the old place. One that keeps moving between
		// two surfaces would cost rays in every frame, and its light would flicker. After PROBE_MOVES moves in a row it stays where
		// it is, unless that is inside geometry. Then it still moves in its regular updates
		uint moves = info >> PROBE_MOVES_SHIFT & PROBE_MOVES, before = info >> PROBE_UPDATES_SHIFT & PROBE_UPDATES;
		// An update that drops the stored light is the first one again. After one with fewer rays than the probe should have, the next one is
		bool rough = count < WantedRays(float3(UnpackCell(ProbeCell[probe])) * spacing);
		uint updates = rough ? 0 : (info & PROBE_RELIT ? 1 : min(before + 1, PROBE_UPDATES));
		// SettleProbesCS.hlsl has placed new probes with the rays of a whole update. Those of one with few rays differ, and would undo it
		bool moving = count != FEW_RAYS && Moves(offset, target, spacing);
		if (moving && (moves < PROBE_MOVES || (inside && before > 0))) {
			ProbeOffsetRW[probe] = PackOffset(target, spacing);
			updates = 0;
		}
		if (count != FEW_RAYS)
			moves = moving ? min(moves + 1, PROBE_MOVES) : 0;

		// Inside geometry a probe gets no light. What it has when it is free again is old, so it counts as a new one
		bool freed = !inside && (info & PROBE_INSIDE);
		if (freed)
			updates = 0;
		// The share of rain that reaches the probe
		float2 rain = 0.0;
		[loop] for (uint i = 0; i < THREADS; i++)
			rain += GroupRain[i];
		float shelter = inside || !HasSky() ? 0.0 : rain.x / max(rain.y, 1e-6);
		ProbeInfoRW[probe] = backfaces * PROBE_BACKFACES / max(traced, 1) | uint(shelter * float(PROBE_SHELTER) + 0.5) << PROBE_SHELTER_SHIFT | (inside ? PROBE_INSIDE : 0) | (info & (PROBE_GROUPS << PROBE_GROUPS_SHIFT | PROBE_GRID << PROBE_GRID_SHIFT)) |
		                     updates << PROBE_UPDATES_SHIFT | moves << PROBE_MOVES_SHIFT | (freed ? 0 : PROBE_TRACED);
		ProbeAgeRW[probe] = 0.0;
	}
}

[numthreads(RTGI::THREADS, 1, 1)] void main(uint3 groupID : SV_GroupID, uint thread : SV_GroupIndex) {
	uint listed = TraceList[groupID.x], count = RTGI::RayCount(listed), first = RTGI::ListedGroup(listed) * RTGI::RAY_GROUP, ray;
	[loop] for (ray = thread; ray < RTGI::PlacingRays(count); ray += RTGI::THREADS)
	{
		GroupRanges[ray] = RTGI::UnpackRay(Rays[first + ray]).w;
		GroupTowards[ray] = RTGI::RayDirection(ray, count);
	}
	static const float RAIN_CONE = 8.0;  // Cosine power
	float2 rain = 0.0;
	[branch] if (RTGI::HasSky())
	{
		[loop] for (ray = thread; ray < count; ray += RTGI::THREADS)
		{
			float weight = pow(saturate(dot(RTGI::RayDirection(ray, count), RTGI::RainSource)), RAIN_CONE);
			rain += float2(RTGI::Missed(RTGI::UnpackRay(Rays[first + ray]).w) ? weight : 0.0, weight);
		}
	}
	GroupRain[thread] = rain;
	GroupMemoryBarrierWithGroupSync();
	if (thread == 0)
		RTGI::Move(RTGI::ListedProbe(listed), count);
}
