#include "RTGI/Bvh.hlsli"
#include "RTGI/Placement.hlsli"

namespace RTGI
{
	static const uint THREADS = 32;  // One per ray that places a probe
	static const uint STEPS = 4;     // Most moves
}

StructuredBuffer<uint> TraceList : register(t11);
RWStructuredBuffer<uint> ProbeOffsetRW : register(u0);
RWStructuredBuffer<uint> ProbeInfoRW : register(u1);

groupshared float3 GroupOffset;
groupshared uint GroupSettled;

// Moves new probes out of geometry and away from surfaces before they gather light. MoveProbesCS.hlsl only moves a probe after
// it has been traced, and the light from its old place would be on screen until its next update. The same rays decide in both,
// but these are short, as a probe never leaves its cell
[numthreads(RTGI::THREADS, 1, 1)] void main(uint3 groupID : SV_GroupID, uint thread : SV_GroupIndex) {
	RTGI::GroupThread = thread;
	uint entry = groupID.x, count = RTGI::RayCount(TraceList[0]);
	uint probe = entry < RTGI::MOST_RAYS / count ? RTGI::ListedProbe(TraceList[entry]) : 0, info = ProbeInfoRW[probe];
	float spacing = RTGI::GridSpacing(RTGI::ProbeGrid(info));
	float3 point0 = float3(RTGI::UnpackCell(RTGI::ProbeCell[probe])) * spacing;
	float3 direction = RTGI::RayDirection(thread, RTGI::RAYS_PER_PROBE);
	if (thread == 0) {
		GroupOffset = RTGI::UnpackOffset(ProbeOffsetRW[probe], spacing);
		GroupSettled = entry >= RTGI::MOST_RAYS / count || (info & RTGI::PROBE_TRACED) ? 1 : 0;
	}
	GroupTowards[thread] = direction;
	RTGI::SceneRoot = RTGI::STILL_ROOT;
	GroupMemoryBarrierWithGroupSync();
	[loop] for (uint i = 0; i < RTGI::STEPS; i++)
	{
		[branch] if (!GroupSettled)
		{
			RTGI::Hit hit;
			float limit = 2.0 * spacing, range = limit;
			bool found = RTGI::Trace(point0 + GroupOffset, direction, limit, false, 0, hit);
			// A short ray also ends at clear water if the ground is out of reach, where those of MoveProbesCS.hlsl pass it
			[branch] if (found && RTGI::UnderWater(hit) && hit.range == hit.surface)
				found = RTGI::Trace(point0 + GroupOffset, direction, RTGI::RAY_LENGTH, false, 0, hit);
			if (found)
				range = RTGI::IsInside(hit) ? -max(hit.range, 1e-3) : hit.range;
			GroupRanges[thread] = range;
		}
		GroupMemoryBarrierWithGroupSync();
		[branch] if (thread == 0 && !GroupSettled)
		{
			uint backfaces, traced;
			float3 target = RTGI::WantedOffset(RTGI::THREADS, GroupOffset, spacing, backfaces, traced);
			if (RTGI::Moves(GroupOffset, target, spacing)) {
				uint packed = RTGI::PackOffset(target, spacing);
				ProbeOffsetRW[probe] = packed;
				GroupOffset = RTGI::UnpackOffset(packed, spacing);
			} else
				GroupSettled = 1;
		}
		GroupMemoryBarrierWithGroupSync();
	}
	// A probe that moves between two surfaces stays where it is, see MoveProbesCS.hlsl
	if (thread == 0 && !GroupSettled)
		ProbeInfoRW[probe] = info | RTGI::PROBE_MOVES << RTGI::PROBE_MOVES_SHIFT;
}
