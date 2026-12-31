#define CACHE_SLOTS_READ t38
#define CACHE_DIRECT t39
#define CACHE_INDIRECT t40
#define CACHE_STATE t41
#include "Common/Color.hlsli"
#include "RTGI/RadianceCache.hlsli"

StructuredBuffer<uint2> RayCells : register(t11);  // See TraceProbesCS.hlsl
RWStructuredBuffer<uint2> RaysRW : register(u0);
RWStructuredBuffer<uint2> ShownRaysRW : register(u1);  // See TraceProbesCS.hlsl. This pass replaces x with their light

// Adds the light that the hits of the probes' rays reflect to what the rays carry. The reflections get it as the view would show the
// hits, so that they match what is beside them. The diffuse light gets more, see BounceAlbedo and LeakedLight in Shading.hlsli. Runs with the
// thread groups of TraceProbesCS
[numthreads(64, 1, 1)] void main(uint index : SV_DispatchThreadID) {
	uint2 cell = RayCells[index];
	uint2 ray = RaysRW[index];
	uint2 shown = ShownRaysRW[index];
	ShownRaysRW[index] = shown.y;
	if (cell.x == RTGI::NO_CELL && !cell.y)
		return;
	float3 direct = 0.0, bounced = 0.0;
	uint stored = RTGI::StoredCell(cell.x);
	bool known = false;
	if (stored != RTGI::NO_CELL)
		known = RTGI::ReadCell(stored, direct, bounced);
	if (!known)
		bounced = RTGI::MultiBounce ? RTGI::UnknownLight(RTGI::UnpackPlane(ray)) : 0.0;
	// Surfaces on screen only show the directional light that just bounces if they also get the game's
	float3 sunlit = RTGI::AddBouncedSun(direct, RTGI::UnpackPlane(ray));
	ShownRaysRW[index] = RTGI::PackRadiance(RTGI::UnpackRadiance(shown.y) + RTGI::UnpackShare(shown.x) * ((RTGI::GameLight ? sunlit : direct) + bounced));
	RaysRW[index] = uint2((ray.x & RTGI::RAY_WATER) | RTGI::PackRadiance(RTGI::UnpackRay(ray).rgb + RTGI::UnpackShare(cell.y) * (sunlit + bounced)), ray.y);
}
