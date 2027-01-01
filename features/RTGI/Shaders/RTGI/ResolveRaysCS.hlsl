#define CACHE_SLOTS_READ t38
#define CACHE_DIRECT t39
#define CACHE_INDIRECT t40
#define CACHE_STATE t41
#include "Common/Color.hlsli"
#include "RTGI/RadianceCache.hlsli"

StructuredBuffer<uint> ProbeInfo : register(t7);
StructuredBuffer<uint2> RayCells : register(t11);  // See TraceProbesCS.hlsl
StructuredBuffer<uint> RayGroups : register(t14);  // See ListProbe
RWStructuredBuffer<uint2> RaysRW : register(u0);
RWStructuredBuffer<uint2> ShownRaysRW : register(u1);  // See TraceProbesCS.hlsl. This pass replaces x with their light
RWStructuredBuffer<uint> KeptRaysRW : register(u2);    // KEPT_RAYS for each probe, see PackKeptRay

namespace RTGI
{
	// Light of a ray with what its hit reflects. shown: the same for reflections, packed
	float3 Resolve(uint2 cell, uint2 ray, inout uint2 shown)
	{
		float3 radiance = UnpackRadiance(ray.x), direct = 0.0, bounced = 0.0;
		[branch] if (cell.x == NO_CELL && !cell.y)
		{
			shown = shown.y;
			return radiance;
		}
		uint stored = StoredCell(cell.x);
		bool known = false;
		if (stored != NO_CELL)
			known = ReadCell(stored, direct, bounced);
		if (!known)
			bounced = MultiBounce ? UnknownLight(UnpackPlane(ray)) : 0.0;
		// Surfaces on screen only show the directional light that just bounces if they also get the game's
		float3 sunlit = AddBouncedSun(direct, UnpackPlane(ray));
		shown = PackRadiance(UnpackRadiance(shown.y) + UnpackShare(shown.x) * ((GameLight ? sunlit : direct) + bounced));
		return radiance + UnpackShare(cell.y) * (sunlit + bounced);
	}
}

// Adds the light that the hits of the probes' rays reflect to what the rays carry. The reflections get it as the view would show the
// hits, so that they match what is beside them. The diffuse light gets more, see BounceAlbedo and LeakedLight in Shading.hlsli. Runs with the
// thread groups of TraceProbesCS
[numthreads(RTGI::RAY_GROUP, 1, 1)] void main(uint3 groupID : SV_GroupID, uint thread : SV_GroupIndex) {
	uint index = groupID.x * RTGI::RAY_GROUP + thread, listed = RayGroups[groupID.x];
	uint2 ray = RaysRW[index], shown = ShownRaysRW[index];
	float3 radiance = RTGI::Resolve(RayCells[index], ray, shown);
	ShownRaysRW[index] = shown;
	RaysRW[index] = uint2(RTGI::PackRadiance(radiance), ray.y);
	uint probe = RTGI::ListedProbe(listed), number = RTGI::ListedGroup(listed) * RTGI::RAY_GROUP + thread, first = RTGI::FirstLight(RTGI::RayCount(listed));
	if (number >= first)
		KeptRaysRW[probe * RTGI::KEPT_RAYS + number - first] = RTGI::PackKeptRay(radiance, RTGI::UnpackRay(ray).w / RTGI::GridSpacing(RTGI::ProbeGrid(ProbeInfo[probe])));
}
