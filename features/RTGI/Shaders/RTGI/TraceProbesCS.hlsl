#define PROBE_USE u1
#define PROBE_REQUESTS u2
#define PROBE_REQUEST_COUNT u3
#define PROBE_TABLE u4
#include "RTGI/Shading.hlsli"

StructuredBuffer<uint> TraceList : register(t11);
RWStructuredBuffer<uint2> RaysRW : register(u0);  // RAYS_PER_PROBE for each entry of the list

namespace RTGI
{
	static const uint GROUP = 64;
	static const uint GROUPS_PER_PROBE = RAYS_PER_PROBE / GROUP;  // Mirrors TRACE_GROUPS in ScheduleProbesCS.hlsl

	// Light that a ray brings through what it hits, so that places without any light do not turn black. In full from a
	// distance of 10 m on and less before, which keeps corners dark. Rays that miss bring it on top of the sky's light
	float3 LeakedLight(float3 direction, float range)
	{
		static const float FULL_RANGE = 700.0;
		float share = SkylightLeaking * saturate(range / FULL_RANGE);
		float3 light = 0.0;
		[branch] if (share > 0.0)
			light = share * FarRadiance(direction);
		return light;
	}

	void TraceRay(uint entry, uint ray)
	{
		uint probe = TraceList[entry];
		bool still = ray < FIXED_RAYS;
		// Without light rays, an inactive probe still notices when a surface comes near
		if (!still && (ProbeInfo[probe] & PROBE_INACTIVE))
			return;
		float3 origin = float3(UnpackCell(ProbeCell[probe])) * Spacing + UnpackOffset(ProbeOffset[probe]);
		float3 direction = RayDirection(ray);
		uint seed = Hash(probe * RAYS_PER_PROBE + ray + Hash(Frame));

		float3 radiance = 0.0, plane = -direction;
		float range;
		Hit hit;
		if (!Trace(origin, direction, RAY_LENGTH, false, seed, hit)) {
			range = MAX_RAY_DISTANCE;
			if (!still)
				radiance = FarRadiance(direction) + EffectLight(hit) + LeakedLight(direction, RAY_LENGTH);
		} else if (!hit.frontFace && !(LoadInstance(hit.instance).flags & INSTANCE_HOLLOW)) {
			// The probe is inside solid geometry. Leaves, tents and other sheets have no inside. A probe exactly on a
			// floor hits its back at distance 0, which must stay negative
			range = -max(hit.range, 1e-3);
		} else {
			range = min(hit.range, 0.98 * MAX_RAY_DISTANCE);  // Longer means the sky, see Missed
			[branch] if (!still)
			{
				plane = HitPlane(hit, direction);
				float3 normal = HitNormal(hit);
				float3 albedo = HitAlbedo(hit, normal), position = origin + direction * range;
				normal = hit.frontFace ? normal : -normal;
				if (MultiBounce && Seen(probe)) {  // Without further bounces, hits read no probes
					MarkProbes(position, normal, -direction, false);
					// HitRadiance also gathers at the water's surface
					if (hit.surface < hit.range)
						MarkProbes(origin + direction * hit.surface, float3(0.0, 0.0, 1.0), -direction, false);
				}
				radiance = HitRadiance(hit, position, normal, albedo, HitGlow(hit, albedo), -direction, RoomOf(hit.instance), seed) + EffectLight(hit);
				radiance = Fogged(radiance, origin, direction, range) + LeakedLight(direction, range);
			}
		}
		// The fixed rays carry no light. They tell MoveProbesCS about water instead, whose surface is not their hit if the ground
		// below is visible
		if (still)
			radiance = InNextCell(hit.surface, direction) ? 1.0 : 0.0;
		RaysRW[entry * RAYS_PER_PROBE + ray] = PackRay(radiance, range, plane);
	}
}

// Each group traces rays of one probe with similar directions, so that the traversal is coherent
[numthreads(RTGI::GROUP, 1, 1)] void main(uint3 groupID : SV_GroupID, uint thread : SV_GroupIndex) {
	RTGI::GroupThread = thread;
	RTGI::TraceRay(groupID.x / RTGI::GROUPS_PER_PROBE, groupID.x % RTGI::GROUPS_PER_PROBE * RTGI::GROUP + thread);
}
