#include "RTGI/Common.hlsli"

RWStructuredBuffer<uint2> ProbeCellRW : register(u0);
RWStructuredBuffer<uint> ProbeInfoRW : register(u1);
RWStructuredBuffer<uint> FreeProbesRW : register(u2);

// Releases all probes. The caller clears the table
[numthreads(64, 1, 1)] void main(uint probe : SV_DispatchThreadID) {
	ProbeCellRW[probe] = 0;
	ProbeInfoRW[probe] = 0;
	FreeProbesRW[probe + 1] = probe;
	if (probe == 0)
		FreeProbesRW[0] = RTGI::POOL;
}
