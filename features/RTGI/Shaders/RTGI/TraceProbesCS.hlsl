#define PROBE_USE u2
#define PROBE_REQUESTS u3
#include "RTGI/Shading.hlsli"

StructuredBuffer<uint2> TraceList : register(t11);
RWStructuredBuffer<uint2> RaysRW : register(u0);
RWStructuredBuffer<uint2> PreviousRaysRW : register(u1);  // Last values of the rays this frame's slices replace

namespace RTGI
{
	static const uint GROUP = 64;

	// A group traces the same ray index of 64 probes. Those mostly share a direction, so the traversal is coherent
	void TraceRay(uint index)
	{
		uint fullRays = (FullCount + GROUP - 1) / GROUP * GROUP * FIRST_RAYS;
		bool full = index < fullRays;
		uint place = full ? index : index - fullRays, rays = full ? FIRST_RAYS : SLICE_RAYS;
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
		} else if (!hit.frontFace && !(LoadInstance(hit.instance).flags & INSTANCE_ALPHA_TESTED)) {
			// The probe is inside solid geometry. Alpha tested meshes such as leaves have no inside. A probe exactly on a
			// floor hits its back at distance 0, which must stay negative
			range = -max(hit.range, 1e-3);
		} else {
			range = min(hit.range, 0.98 * MAX_RAY_DISTANCE);  // Longer means the sky, see Missed
			float3 normal = HitNormal(hit);
			float3 albedo = HitAlbedo(hit, normal);
			if (MultiBounce && Seen(probe)) {  // Without further bounces, hits read no probes
				MarkProbes(origin + direction * range, hit.frontFace ? normal : -normal, -direction, false);
				// HitRadiance also gathers at the water's surface
				if (hit.surface < hit.range)
					MarkProbes(origin + direction * hit.surface, float3(0.0, 0.0, 1.0), -direction, false);
			}
			radiance = HitRadiance(hit, origin + direction * range, hit.frontFace ? normal : -normal, albedo, HitGlow(hit, albedo), -direction, seed) + EffectLight(hit);
		}

		uint slot = probe * RAYS_PER_PROBE + ray;
		if (!full) {
			PreviousRaysRW[listed * SLICE_RAYS + j] = RaysRW[slot];
		} else {
			// Marks the rays that are not traced yet, so that nothing is subtracted for them later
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
