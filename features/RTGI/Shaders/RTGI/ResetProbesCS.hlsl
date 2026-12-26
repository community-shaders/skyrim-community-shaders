#include "RTGI/Common.hlsli"

StructuredBuffer<uint2> ResetList : register(t0);  // Probe and its new table index
RWStructuredBuffer<uint2> RaysRW : register(u0);
RWStructuredBuffer<uint> ProbeInfoRW : register(u1);
RWStructuredBuffer<float4> ProbeDataRW : register(u2);
RWStructuredBuffer<float> ProbeVariabilityRW : register(u3);
RWStructuredBuffer<uint> ProbeCellRW : register(u4);

// Clears probes that were assigned to another grid point. They are not gathered until traced
[numthreads(RTGI::RAYS_PER_PROBE, 1, 1)] void main(uint3 groupID : SV_GroupID, uint ray : SV_GroupIndex) {
	uint probe = ResetList[groupID.x].x;
	RaysRW[probe * RTGI::RAYS_PER_PROBE + ray] = 0;
	if (ray == 0) {
		ProbeInfoRW[probe] = 0;
		ProbeDataRW[probe] = 0.0;
		ProbeVariabilityRW[probe] = 0.0;
		ProbeCellRW[probe] = ResetList[groupID.x].y;
	}
}
