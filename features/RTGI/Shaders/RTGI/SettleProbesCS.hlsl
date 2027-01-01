#include "RTGI/Bvh.hlsli"
#include "RTGI/Placement.hlsli"

namespace RTGI
{
	static const uint THREADS = 32;  // One per ray that places a probe
}

StructuredBuffer<uint> ProbeInfo : register(t7);
StructuredBuffer<uint> TraceList : register(t11);
RWStructuredBuffer<uint> ProbeOffsetRW : register(u0);

// Moves new probes out of geometry and away from surfaces before they gather light. MoveProbesCS.hlsl only moves a probe after
// it has been traced, and the light from its old place would be on screen until its next update. The same rays decide in both,
// but these are short, as a probe never leaves its cell. One that is not in its final place after this step moves on from there
// with its updates
[numthreads(RTGI::THREADS, 1, 1)] void main(uint3 groupID : SV_GroupID, uint thread : SV_GroupIndex) {
	RTGI::GroupThread = thread;
	uint probe = RTGI::ListedProbe(TraceList[groupID.x]), info = ProbeInfo[probe];
	if (info & RTGI::PROBE_TRACED)
		return;
	float spacing = RTGI::GridSpacing(RTGI::ProbeGrid(info)), range = 2.0 * spacing;
	float3 origin = float3(RTGI::UnpackCell(RTGI::ProbeCell[probe])) * spacing, direction = RTGI::RayDirection(thread, RTGI::RAYS_PER_PROBE);
	RTGI::SceneRoot = RTGI::STILL_ROOT;
	RTGI::Hit hit;
	bool found = RTGI::Trace(origin, direction, range, false, 0, hit);
	// A short ray also ends at clear water if the ground is out of reach, where those of MoveProbesCS.hlsl pass it
	[branch] if (found && RTGI::UnderWater(hit) && hit.range == hit.surface)
		found = RTGI::Trace(origin, direction, RTGI::RAY_LENGTH, false, 0, hit);
	if (found)
		range = RTGI::IsInside(hit) ? -max(hit.range, 1e-3) : hit.range;
	GroupRanges[thread] = range;
	GroupTowards[thread] = direction;
	GroupMemoryBarrierWithGroupSync();
	[branch] if (thread == 0)
	{
		uint backfaces, traced;
		float3 target = RTGI::WantedOffset(RTGI::THREADS, 0.0, spacing, backfaces, traced);
		if (RTGI::Moves(0.0, target, spacing))
			ProbeOffsetRW[probe] = RTGI::PackOffset(target, spacing);
	}
}
