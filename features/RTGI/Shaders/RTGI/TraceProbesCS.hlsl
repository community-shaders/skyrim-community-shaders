#define PROBE_USE u2
#define PROBE_REQUESTS u3
#include "RTGI/Shading.hlsli"

StructuredBuffer<uint2> TraceList : register(t11);
RWStructuredBuffer<uint2> RaysRW : register(u0);
RWStructuredBuffer<uint2> PreviousRaysRW : register(u1);  // What the rays of this frame's slices held before

namespace RTGI
{
	static const uint GROUP = 64;

	// A group traces one ray of as many entries. Most of those look the same way, and find their way through the
	// hierarchy together
	void TraceRay(uint index)
	{
		uint fullRays = (FullCount + GROUP - 1) / GROUP * GROUP * FIRST_RAYS;
		bool full = index < fullRays;
		uint place = full ? index : index - fullRays, rays = full ? FIRST_RAYS : SliceRays;
		uint listed = place / (GROUP * rays) * GROUP + place % GROUP, j = place / GROUP % rays;
		if (listed >= (full ? FullCount : SliceCount))
			return;
		uint entry = full ? listed : FullCount + listed;
		uint item = TraceList[entry].x, cycle = TraceList[entry].y;
		uint probe = item & 0xFFFFFF;
		uint ray = EntryRay(entry, item >> 24, j);

		float3 origin = float3(RingCoord(ProbeCell[probe])) * ProbeSpacing(probe) + ProbeData[probe].xyz;
		float3 direction = RayDirection(ray, CycleRotation(cycle));
		uint seed = Hash(probe * RAYS_PER_PROBE + ray + (FixedRay(ray) ? 0 : Hash(cycle)));

		float3 radiance = 0.0;
		float range;
		Hit hit;
		if (!Trace(origin, direction, FAR, false, seed, hit)) {
			range = MAX_RAY_DISTANCE;
			radiance = FarRadiance(direction) + EffectLight(hit);
		} else if (!hit.frontFace && !(Instances[hit.instance].flags & INSTANCE_ALPHA_TESTED)) {
			// The probe looks out of something solid. Leaves have no inside
			range = -hit.range;
		} else {
			range = min(hit.range, 0.98 * MAX_RAY_DISTANCE);  // The last hundredth means the sky
			float3 normal = HitNormal(hit);
			float3 albedo = HitAlbedo(hit, normal);
			if (Seen(probe)) {
				MarkProbes(origin + direction * range, hit.frontFace ? normal : -normal, -direction, false);
				// Water takes from those around its surface as well
				if (UnderWater(hit) && hit.surface < hit.range)
					MarkProbes(origin + direction * hit.surface, float3(0.0, 0.0, 1.0), -direction, false);
			}
			radiance = HitRadiance(hit, origin + direction * range, hit.frontFace ? normal : -normal, albedo, -direction, seed) + EffectLight(hit);
		}

		uint slot = probe * RAYS_PER_PROBE + ray;
		if (!full) {
			PreviousRaysRW[listed * SliceRays + j] = RaysRW[slot];
		} else {
			// The rays it goes without for now are not there to be replaced
			for (uint k = 1; k < RAYS_PER_PROBE / FIRST_RAYS; k++)
				RaysRW[slot + k] = 0;
		}
		RaysRW[slot] = PackRay(radiance, range);
	}
}

[numthreads(RTGI::GROUP, 1, 1)] void main(uint index : SV_DispatchThreadID, uint thread : SV_GroupIndex) {
	RTGI::GroupThread = thread;
	RTGI::TraceRay(index);
}
