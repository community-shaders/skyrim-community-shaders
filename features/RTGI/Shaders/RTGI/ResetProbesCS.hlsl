#include "RTGI/Resources.hlsli"
#include "RTGI/Common.hlsli"

ORG_HEADER_SRV(StructuredBuffer<uint>, ResetList, 0)
ORG_HEADER_UAV(RWStructuredBuffer<uint2>, RaysRW, 0)
ORG_HEADER_UAV(RWStructuredBuffer<uint>, ProbeInfoRW, 1)
ORG_HEADER_UAV(RWStructuredBuffer<float4>, ProbeDataRW, 2)
ORG_HEADER_UAV(RWStructuredBuffer<float>, ProbeVariabilityRW, 3)

// Probes that came into a cascade forget their rays, and stay out of the gather until traced
[numthreads(RTGI::RAYS_PER_PROBE, 1, 1)] void main(uint3 groupID : SV_GroupID, uint ray : SV_GroupIndex) {
	uint probe = ResetList[groupID.x];
	RaysRW[probe * RTGI::RAYS_PER_PROBE + ray] = 0;
	if (ray == 0) {
		ProbeInfoRW[probe] = 0;
		ProbeDataRW[probe] = 0.0;
		ProbeVariabilityRW[probe] = 0.0;
	}
}
