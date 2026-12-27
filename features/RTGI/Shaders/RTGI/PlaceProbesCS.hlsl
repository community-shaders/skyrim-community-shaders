#include "Common/SharedData.hlsli"
#include "RTGI/Common.hlsli"

StructuredBuffer<uint2> TraceList : register(t0);
StructuredBuffer<uint2> Rays : register(t1);
RWStructuredBuffer<uint> ProbeInfoRW : register(u0);
RWStructuredBuffer<float4> ProbeDataRW : register(u1);
RWStructuredBuffer<uint> EventsRW : register(u2);

namespace RTGI
{
	static const float4 UNUSED_ROTATION = float4(0.0, 0.0, 0.0, 1.0);  // The fixed rays never turn

	void Report(uint probe, uint event)
	{
		uint slot;
		InterlockedAdd(EventsRW[0], 1, slot);
		if (slot < MAX_EVENTS)
			EventsRW[slot + 1] = probe | (event << 24);
	}

	// Stores the share of rain that reaches a probe: how many of its rays towards the rain's origin see the sky
	void Shelter(uint entry, uint probe, uint cycle)
	{
		static const float CONE = 8.0;  // Cosine power
		float4 rotation = CycleRotation(cycle);
		float open = 0.0, sum = 0.0;
		[loop] for (uint ray = 0; ray < RAYS_PER_PROBE; ray++)
		{
			float range = UnpackRay(Rays[probe * RAYS_PER_PROBE + ray]).w;
			float weight = range != 0.0 ? pow(saturate(dot(RayDirection(ray, rotation), RainSource)), CONE) : 0.0;
			sum += weight;
			open += Missed(range) ? weight : 0.0;
		}
		if (sum <= 0.0)
			return;
		uint info = ProbeInfoRW[probe];
		float reaches = SharedData::InInterior || SharedData::HideSky ? 0.0 : open / sum;
		// Smoothed, as the rotating rays give varying results near the edge of a roof
		if (entry >= FullCount)
			reaches = lerp(float((info >> PROBE_SHELTER_SHIFT) & PROBE_SHELTER) / float(PROBE_SHELTER), reaches, 0.35);
		uint stored = uint(reaches * float(PROBE_SHELTER) + 0.5);
		ProbeInfoRW[probe] = (info & ~(PROBE_SHELTER << PROBE_SHELTER_SHIFT)) | (stored << PROBE_SHELTER_SHIFT);
	}

	// How far a probe can move in a direction, away from a surface at a distance of nearest: to the middle of a gap, and
	// half way to any surface beside its path. The direction itself is not traced, and close to a corner the ray next to it
	// may miss a wall
	float Room(uint probe, float3 direction, float nearest)
	{
		float closest = 0.0, ahead = 0.0, beside = 1e30;
		[loop] for (uint ray = 0; ray < RAYS_PER_PROBE; ray += FIXED_RAY_STRIDE)
		{
			float along = dot(RayDirection(ray, UNUSED_ROTATION), direction);
			if (along <= 0.0)
				continue;
			float range = abs(UnpackRay(Rays[probe * RAYS_PER_PROBE + ray]).w);
			beside = min(beside, range / along);
			if (along > closest) {
				closest = along;
				ahead = along * range;
			}
		}
		return 0.5 * max(min(ahead - nearest, beside), 0.0);
	}

	// Moves probes out of geometry and away from surfaces, and deactivates those inside geometry or far from any surface.
	// Runs once all stored rays were traced from the current position: after a full trace, or with the last slice of a
	// cycle that began after the last move. MAX_MOVES stops probes between two surfaces from oscillating; a change of
	// their light resets it.
	void Place(uint entry)
	{
		uint2 item = TraceList[entry];
		uint probe = item.x & 0xFFFFFF;
		uint state = asuint(ProbeDataRW[probe].w);
		uint moves = state >> 24;
		float spacing = ProbeSpacing(probe);
		if (entry >= FullCount && (item.x >> 24) + 1 != SLICE_STRIDE)
			return;
		Shelter(entry, probe, item.y);
		if (item.y < (state & 0xFFFFFF))
			return;

		// Only uses the fixed rays, otherwise the probe would never settle
		uint traced = 0, backfaces = 0;
		float nearestBack = 1e30, nearestFront = 1e30;
		uint backRay = 0, frontRay = 0;
		bool near = false;
		[loop] for (uint ray = 0; ray < RAYS_PER_PROBE; ray += FIXED_RAY_STRIDE)
		{
			float range = UnpackRay(Rays[probe * RAYS_PER_PROBE + ray]).w;
			traced += range != 0.0 ? 1 : 0;
			if (range < 0.0) {
				backfaces++;
				if (-range < nearestBack) {
					nearestBack = -range;
					backRay = ray;
				}
			} else if (range > 0.0) {
				if (range < nearestFront) {
					nearestFront = range;
					frontRay = ray;
				}
				// Whether a surface lies within the neighbouring cells
				float3 along = abs(RayDirection(ray, UNUSED_ROTATION));
				near = near || range * max(along.x, max(along.y, along.z)) <= spacing;
			}
		}
		if (traced == 0)
			return;

		bool inside = backfaces * 4 > traced;
		float wanted = min(MinFrontfaceDistance, 0.3 * spacing);  // More would not fit into a corner of the cell

		if (moves < MAX_MOVES) {
			float3 offset = ProbeDataRW[probe].xyz;
			float3 target = offset;
			float reach = 0.45 * spacing;  // Keeps the probe in its cell
			if (inside) {
				// Move out through the nearest back face, and a little further as distances are rounded
				target += RayDirection(backRay, UNUSED_ROTATION) * (nearestBack + max(0.5 * wanted, 0.01 * spacing));
				if (length(target) >= reach)
					target = offset;
			} else if (nearestFront < wanted) {
				// Too close to a surface: move away from it, up to the edge of the cell. Sliding along that edge would bring the
				// probe to the next surface, and from there back again
				float3 away = -RayDirection(frontRay, UNUSED_ROTATION);
				float along = dot(offset, away);
				float edge = sqrt(max(along * along + reach * reach - dot(offset, offset), 0.0)) - along;
				target += away * max(min(min(wanted - nearestFront, Room(probe, away, nearestFront)), edge), 0.0);
			} else {
				// Enough room: move back towards the grid point
				float moved = length(offset);
				if (moved > 0.0)
					target -= offset / moved * min(nearestFront - wanted, moved);
			}
			if (distance(target, offset) > 0.02 * spacing) {
				ProbeDataRW[probe] = float4(target, asfloat((item.y + 1) | ((moves + 1) << 24)));
				Report(probe, EVENT_RETRACE);
				return;
			}
		}

		uint info = ProbeInfoRW[probe];
		// Probes in mid-air light only tall characters, smoke and effects. Below the open sky, the game's ambient light fills
		// in for them. Indoors that is too bright, so there the coarse grid keeps them
		bool inactive = inside || (!near && (spacing < Spacing || !(SharedData::InInterior || SharedData::HideSky)));
		if (inactive != ((info & PROBE_INACTIVE) != 0)) {
			ProbeInfoRW[probe] = (info & ~PROBE_INACTIVE) | (inactive ? PROBE_INACTIVE : 0);
			Report(probe, inactive ? EVENT_INACTIVE : EVENT_ACTIVE);
		}
	}
}

[numthreads(16, 1, 1)] void main(uint entry : SV_DispatchThreadID) {
	if (entry < RTGI::FullCount + RTGI::SliceCount)
		RTGI::Place(entry);
}
