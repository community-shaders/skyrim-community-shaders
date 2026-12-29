#include "RTGI/Common.hlsli"

StructuredBuffer<uint> Requests : register(t0);
Buffer<uint> RequestCount : register(t1);
RWBuffer<uint> ProbeTableRW : register(u0);
RWStructuredBuffer<uint2> ProbeCellRW : register(u1);
RWStructuredBuffer<uint> ProbeInfoRW : register(u2);
RWStructuredBuffer<uint> ProbeOffsetRW : register(u3);
RWStructuredBuffer<uint> ProbeUseRW : register(u4);
RWStructuredBuffer<float> ProbeAgeRW : register(u5);
RWStructuredBuffer<uint> FreeProbesRW : register(u6);  // Their number, then their indices

// Assigns free probes to the requested grid points
[numthreads(64, 1, 1)] void main(uint index : SV_DispatchThreadID) {
	if (index >= min(RequestCount[3], RTGI::MAX_REQUESTS))
		return;
	uint place = Requests[index], before;
	InterlockedAdd(FreeProbesRW[0], -1, before);
	if (int(before) <= 0) {
		// The point may be requested again
		InterlockedAdd(FreeProbesRW[0], 1);
		ProbeTableRW[place] = 0;
		return;
	}
	uint probe = FreeProbesRW[before];
	ProbeTableRW[place] = probe + RTGI::TABLE_PROBES;
	ProbeCellRW[probe] = RTGI::PackCell(RTGI::TableCoord(place));
	ProbeInfoRW[probe] = 0;
	ProbeOffsetRW[probe] = RTGI::PackOffset(0.0);
	ProbeUseRW[probe] = RTGI::Frame;
	ProbeAgeRW[probe] = 0.0;
}
