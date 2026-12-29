#define CACHE_DIRECT t38
#define CACHE_INDIRECT t39
#define CACHE_STATE t40
#include "RTGI/RadianceCache.hlsli"

StructuredBuffer<uint2> RayCells : register(t11);  // See TraceProbesCS.hlsl
RWStructuredBuffer<uint2> RaysRW : register(u0);

// Adds the light that the hits of the probes' rays reflect to what the rays carry. Runs with the thread groups of TraceProbesCS
[numthreads(64, 1, 1)] void main(uint index : SV_DispatchThreadID) {
	uint2 cell = RayCells[index];
	if (cell.x == RTGI::NO_CELL && !cell.y)
		return;
	uint2 ray = RaysRW[index];
	float3 direct = 0.0, bounced = 0.0;
	if (cell.x == RTGI::NO_CELL || !RTGI::ReadCell(cell.x, direct, bounced))
		bounced = RTGI::MultiBounce ? RTGI::UnknownLight(RTGI::UnpackPlane(ray)) : 0.0;
	RaysRW[index] = uint2((ray.x & RTGI::RAY_WATER) | RTGI::PackRadiance(RTGI::UnpackRay(ray).rgb + RTGI::UnpackShare(cell.y) * (direct + bounced)), ray.y);
}
