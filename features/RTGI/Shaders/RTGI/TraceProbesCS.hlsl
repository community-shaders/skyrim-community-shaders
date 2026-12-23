#include "RTGI/Shading.hlsli"

StructuredBuffer<uint2> TraceList : register(t11);
RWStructuredBuffer<uint2> RaysRW : register(u0);
RWStructuredBuffer<uint2> PreviousRaysRW : register(u1);  // What the rays of this frame's slices held before

namespace RTGI
{
	void TraceRay(uint index)
	{
		uint fullRays = FullCount * RAYS_PER_PROBE;
		uint sliceRay = index - fullRays;
		bool full = index < fullRays;
		uint entry = full ? index / RAYS_PER_PROBE : FullCount + sliceRay / SliceRays;
		uint j = full ? index % RAYS_PER_PROBE : sliceRay % SliceRays;
		if (entry >= FullCount + SliceCount)
			return;
		uint item = TraceList[entry].x, cycle = TraceList[entry].y;
		uint probe = item & 0xFFFFFF;
		uint ray = EntryRay(entry, item >> 24, j);

		float spacing;
		float3 origin = ProbeGridPosition(probe, spacing) + ProbeData[probe].xyz;
		float3 direction = RayDirection(ray, CycleRotation(cycle));
		uint seed = Hash(probe * RAYS_PER_PROBE + ray + (FixedRay(ray) ? 0 : Hash(cycle)));

		float3 radiance = 0.0;
		float range;
		Hit hit;
		if (!Trace(origin, direction, FAR, false, seed, hit)) {
			range = MAX_RAY_DISTANCE;
			radiance = FarRadiance(direction);
		} else if (!hit.frontFace && !(Instances[hit.instance].flags & INSTANCE_ALPHA_TESTED)) {
			// The probe looks out of something solid. Leaves have no inside
			range = -hit.range;
		} else {
			range = min(hit.range, 0.98 * MAX_RAY_DISTANCE);  // The last hundredth means the sky
			float3 normal = HitNormal(hit);
			float3 albedo = HitAlbedo(hit, normal);
			radiance = ShadeHit(origin + direction * range, hit.frontFace ? normal : -normal, albedo, -direction, seed);
		}

		uint slot = probe * RAYS_PER_PROBE + ray;
		if (!full)
			PreviousRaysRW[sliceRay] = RaysRW[slot];
		RaysRW[slot] = PackRay(radiance, range);
	}
}

[numthreads(64, 1, 1)] void main(uint index : SV_DispatchThreadID) {
	RTGI::TraceRay(index);
}
