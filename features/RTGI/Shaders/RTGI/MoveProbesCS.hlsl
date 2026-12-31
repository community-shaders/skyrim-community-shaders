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

groupshared uint GroupNear;                   // Whether one of the rays that place the probe met water nearby, or something that moves
groupshared float2 GroupRain[RTGI::THREADS];  // Weight of a thread's rays towards the rain's origin that see the sky, and of all

namespace RTGI
{
	// Moves a probe out of geometry and away from surfaces, and deactivates it inside geometry or far from any surface. It
	// only uses rays that never change their directions, as a probe would not settle otherwise
	void Move(uint probe, uint count)
	{
		uint info = ProbeInfoRW[probe];
		float spacing = GridSpacing(ProbeGrid(info));
		bool near = GroupNear != 0;
		[loop] for (uint ray = 0; ray < PlacingRays(count); ray++)
			near = near || (GroupRanges[ray] > 0.0 && InNextCell(GroupRanges[ray], GroupTowards[ray], spacing));
		uint backfaces, traced;
		float3 offset = UnpackOffset(ProbeOffsetRW[probe], spacing), target = WantedOffset(PlacingRays(count), offset, spacing, backfaces, traced);
		bool inside = backfaces * 4 > traced;

		// A moved probe is traced again as soon as possible, without the history of the old place. One that keeps moving between
		// two surfaces would cost rays in every frame, and its light would flicker. After PROBE_MOVES moves in a row it stays where
		// it is, unless that is inside geometry. Then it still moves in its regular updates
		uint moves = info >> PROBE_MOVES_SHIFT & PROBE_MOVES, before = info >> PROBE_UPDATES_SHIFT & PROBE_UPDATES;
		// An update that drops the stored light is the first one again
		uint updates = info & PROBE_RELIT ? 1 : min(before + 1, PROBE_UPDATES);
		// SettleProbesCS.hlsl has placed new probes with the rays of a whole update. Those of one with few rays differ, and would undo it
		bool moving = count == RAYS_PER_PROBE && Moves(offset, target, spacing);
		if (moving && (moves < PROBE_MOVES || (inside && before > 0))) {
			ProbeOffsetRW[probe] = PackOffset(target, spacing);
			updates = 0;
		}
		if (count == RAYS_PER_PROBE)
			moves = moving ? min(moves + 1, PROBE_MOVES) : 0;

		// Probes in mid-air, away from water too, only light tall characters, smoke and effects. Below the open sky the game's
		// ambient light fills in for them. Indoors that is too bright, so there they stay active
		bool inactive = inside || (!near && HasSky());
		// The maps of a probe that wakes up are old, so it counts as a new one
		bool woken = !inactive && (info & PROBE_INACTIVE);
		if (woken)
			updates = 0;
		// The share of rain that reaches the probe
		float2 rain = 0.0;
		[loop] for (uint i = 0; i < THREADS; i++)
			rain += GroupRain[i];
		float shelter = inactive || !HasSky() ? 0.0 : rain.x / max(rain.y, 1e-6);
		// Smoothed like the light, as other rays find it in every update. Rounded at random, or small steps would be lost
		float kept = inactive || info & PROBE_INACTIVE ? 0.0 : History(info, Hysteresis, ProbeAgeRW[probe], LeastKept(0.0));
		shelter = lerp(shelter * float(PROBE_SHELTER), float(info >> PROBE_SHELTER_SHIFT & PROBE_SHELTER), kept) + HashFloat(probe + Hash(Frame));
		// Rounded down, so that a share at the limit above is within it for those who read it too
		ProbeInfoRW[probe] = backfaces * PROBE_BACKFACES / max(traced, 1) | min(uint(shelter), PROBE_SHELTER) << PROBE_SHELTER_SHIFT | (inactive ? PROBE_INACTIVE : 0) | (info & PROBE_ROUGH ? PROBE_RELIT : 0) | (info & PROBE_GRID << PROBE_GRID_SHIFT) |
		                     updates << PROBE_UPDATES_SHIFT | moves << PROBE_MOVES_SHIFT | (woken ? 0 : PROBE_TRACED);
		ProbeAgeRW[probe] = 0.0;
	}
}

[numthreads(RTGI::THREADS, 1, 1)] void main(uint3 groupID : SV_GroupID, uint thread : SV_GroupIndex) {
	uint entry = groupID.x, count = RTGI::RayCount(TraceList[0]), ray;
	if (thread == 0)
		GroupNear = 0;
	GroupMemoryBarrierWithGroupSync();
	[loop] for (ray = thread; ray < RTGI::PlacingRays(count); ray += RTGI::THREADS)
	{
		uint2 stored = Rays[entry * count + ray];
		float range = RTGI::UnpackRay(stored).w;
		GroupRanges[ray] = range;
		GroupTowards[ray] = RTGI::RayDirection(ray, count);
		if (range != 0.0 && (stored.x & RTGI::RAY_NEAR))
			InterlockedOr(GroupNear, 1);
	}
	static const float RAIN_CONE = 8.0;  // Cosine power
	float2 rain = 0.0;
	[branch] if (RTGI::HasSky())
	{
		[loop] for (ray = thread; ray < count; ray += RTGI::THREADS)
		{
			float weight = pow(saturate(dot(RTGI::RayDirection(ray, count), RTGI::RainSource)), RAIN_CONE);
			rain += float2(RTGI::Missed(RTGI::UnpackRay(Rays[entry * count + ray]).w) ? weight : 0.0, weight);
		}
	}
	GroupRain[thread] = rain;
	GroupMemoryBarrierWithGroupSync();
	if (thread == 0 && entry < RTGI::MOST_RAYS / count)
		RTGI::Move(RTGI::ListedProbe(TraceList[entry]), count);
}
