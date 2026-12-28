#include "RTGI/Common.hlsli"

StructuredBuffer<uint> TraceList : register(t0);
StructuredBuffer<uint2> Rays : register(t1);
Buffer<uint> TraceArguments : register(t2);  // Entries in [3]
RWStructuredBuffer<uint> ProbeInfoRW : register(u0);
RWStructuredBuffer<uint> ProbeOffsetRW : register(u1);
RWStructuredBuffer<float3> ProbeDueRW : register(u2);  // y: seconds since the last update

namespace RTGI
{
	float LoadRange(uint entry, uint ray)
	{
		return UnpackRay(Rays[entry * RAYS_PER_PROBE + ray]).w;
	}

	// The share of rain that reaches a probe: how many of its rays towards the rain's origin see the sky
	float Shelter(uint entry)
	{
		static const float CONE = 8.0;  // Cosine power
		float open = 0.0, sum = 0.0;
		[loop] for (uint ray = 0; ray < RAYS_PER_PROBE; ray++)
		{
			float weight = pow(saturate(dot(RayDirection(ray), RainSource)), CONE);
			sum += weight;
			open += Missed(LoadRange(entry, ray)) ? weight : 0.0;
		}
		return open / max(sum, 1e-6);
	}

	// How far a probe can move in a direction, away from a surface at a distance of nearest: to the middle of a gap, and
	// half way to any surface beside its path. The direction itself is not traced, and close to a corner the ray next to it
	// may miss a wall
	float Room(uint entry, float3 direction, float nearest)
	{
		float closest = 0.0, ahead = 0.0, beside = 1e30;
		[loop] for (uint ray = 0; ray < FIXED_RAYS; ray++)
		{
			float along = dot(RayDirection(ray), direction);
			if (along <= 0.0)
				continue;
			float range = abs(LoadRange(entry, ray));
			beside = min(beside, range / along);
			if (along > closest) {
				closest = along;
				ahead = along * range;
			}
		}
		return 0.5 * max(min(ahead - nearest, beside), 0.0);
	}

	// Moves a probe out of geometry and away from surfaces, and deactivates it inside geometry or far from any surface. Only
	// uses the fixed rays, as a probe would never settle if the directions changed
	void Move(uint entry)
	{
		uint probe = TraceList[entry], info = ProbeInfoRW[probe];
		uint backfaces = 0, backRay = 0, frontRay = 0;
		float nearestBack = 1e30, nearestFront = 1e30;
		bool near = false;
		[loop] for (uint ray = 0; ray < FIXED_RAYS; ray++)
		{
			float4 stored = UnpackRay(Rays[entry * RAYS_PER_PROBE + ray]);
			float range = stored.w;
			near = near || stored.r > 0.5;  // Water, see TraceProbesCS
			if (range < 0.0) {
				backfaces++;
				if (-range < nearestBack) {
					nearestBack = -range;
					backRay = ray;
				}
			} else {
				if (range < nearestFront) {
					nearestFront = range;
					frontRay = ray;
				}
				near = near || InNextCell(range, RayDirection(ray));
			}
		}

		bool inside = backfaces * 4 > FIXED_RAYS;
		float wanted = MinFrontfaceDistance;
		float reach = 0.45 * Spacing;  // Keeps the probe in its cell
		float3 offset = UnpackOffset(ProbeOffsetRW[probe]), target = offset;
		if (inside) {
			// Through the nearest back face, and a little further as distances are rounded
			target += RayDirection(backRay) * (nearestBack + max(0.5 * wanted, 0.01 * Spacing));
			if (length(target) >= reach)
				target = offset;
		} else if (nearestFront < wanted) {
			// Away from a surface that is too close, up to the edge of the cell. Sliding along that edge would bring the probe
			// to the next surface, and from there back again
			float3 away = -RayDirection(frontRay);
			float along = dot(offset, away);
			float edge = sqrt(max(along * along + reach * reach - dot(offset, offset), 0.0)) - along;
			target += away * max(min(min(wanted - nearestFront, Room(entry, away, nearestFront)), edge), 0.0);
		} else {
			// Back towards the grid point if there is enough room
			float moved = length(offset);
			if (moved > 0.0)
				target -= offset / moved * min(nearestFront - wanted, moved);
		}

		// A moved probe is traced again as soon as possible, without the history of the old place. One that keeps moving between
		// two surfaces would cost rays in every frame, so after PROBE_MOVES moves in a row the trace that follows a move does not
		// move it again, and it stays until its regular update
		uint moves = info >> PROBE_MOVES_SHIFT & PROBE_MOVES, before = info >> PROBE_UPDATES_SHIFT & PROBE_UPDATES, updates = min(before + 1, PROBE_UPDATES);
		bool moving = distance(target, offset) > 0.02 * Spacing;
		if (moving && (moves < PROBE_MOVES || before > 0)) {
			ProbeOffsetRW[probe] = PackOffset(target);
			updates = 0;
		}
		moves = moving ? min(moves + 1, PROBE_MOVES) : 0;

		// Probes in mid-air, away from water too, only light tall characters, smoke and effects. Below the open sky the game's
		// ambient light fills in for them. Indoors that is too bright, so there they stay active
		bool inactive = inside || (!near && HasSky());
		// The maps of a probe that wakes up are old, so it fades in like a new one
		bool woken = !inactive && (info & PROBE_INACTIVE);
		if (woken)
			updates = 0;
		float shelter = 0.0;
		[branch] if (!inactive && HasSky())
			shelter = Shelter(entry);
		ProbeInfoRW[probe] = backfaces | uint(shelter * float(PROBE_SHELTER) + 0.5) << PROBE_SHELTER_SHIFT | (inactive ? PROBE_INACTIVE : 0) | (woken ? 0 : info & (PROBE_FADE << PROBE_FADE_SHIFT)) |
		                     updates << PROBE_UPDATES_SHIFT | moves << PROBE_MOVES_SHIFT | (woken ? 0 : PROBE_TRACED);
		ProbeDueRW[probe].y = 0.0;
	}
}

[numthreads(16, 1, 1)] void main(uint entry : SV_DispatchThreadID) {
	if (entry < min(RTGI::MOST_TRACED, TraceArguments[3]))
		RTGI::Move(entry);
}
