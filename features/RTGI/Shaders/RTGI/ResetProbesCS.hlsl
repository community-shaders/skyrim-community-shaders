#include "RTGI/Common.hlsli"

StructuredBuffer<uint2> ResetList : register(t0);  // Probe and its new table index
RWStructuredBuffer<uint> ProbeInfoRW : register(u0);
RWStructuredBuffer<float4> ProbeDataRW : register(u1);
RWStructuredBuffer<uint> ProbeCellRW : register(u2);

// Clears the state of probes that were assigned to another grid point. They are not gathered until traced, and their first
// trace replaces all their rays
[numthreads(1, 1, 1)] void main(uint3 groupID : SV_GroupID) {
	uint probe = ResetList[groupID.x].x;
	ProbeInfoRW[probe] = 0;
	ProbeDataRW[probe] = 0.0;
	ProbeCellRW[probe] = ResetList[groupID.x].y;
}
