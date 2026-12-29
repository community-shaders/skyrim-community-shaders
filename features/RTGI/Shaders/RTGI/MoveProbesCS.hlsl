#include "RTGI/Common.hlsli"

StructuredBuffer<uint> TraceList : register(t0);
StructuredBuffer<uint2> Rays : register(t1);
Buffer<uint> TraceArguments : register(t2);  // Entries in [3]
RWStructuredBuffer<uint> ProbeInfoRW : register(u0);
RWStructuredBuffer<uint> ProbeOffsetRW : register(u1);
RWStructuredBuffer<float> ProbeAgeRW : register(u2);  // Seconds since the last update

namespace RTGI
{
	float LoadRange(uint first, uint ray)
	{
		return UnpackRay(Rays[first + ray]).w;
	}

	// The share of rain that reaches a probe: how many of its rays towards the rain's origin see the sky
	float Shelter(uint first, uint count)
	{
		static const float CONE = 8.0;  // Cosine power
		float open = 0.0, sum = 0.0;
		[loop] for (uint ray = 0; ray < count; ray++)
		{
			float weight = pow(saturate(dot(RayDirection(ray, count), RainSource)), CONE);
			sum += weight;
			open += Missed(LoadRange(first, ray)) ? weight : 0.0;
		}
		return open / max(sum, 1e-6);
	}

	// How far a probe can move in a direction, away from a surface at a distance of nearest: to the middle of a gap, and
	// half way to any surface beside its path. The direction itself is not traced, and close to a corner the ray next to it
	// may miss a wall
	float Room(uint first, uint count, float3 direction, float nearest)
	{
		float closest = 0.0, ahead = 0.0, beside = 1e30;
		[loop] for (uint ray = 0; ray < PlacingRays(count); ray++)
		{
			float along = dot(RayDirection(ray, count), direction), range = abs(LoadRange(first, ray));
			if (along <= 0.0 || range <= 0.0)
				continue;
			beside = min(beside, range / along);
			if (along > closest) {
				closest = along;
				ahead = along * range;
			}
		}
		return 0.5 * max(min(ahead - nearest, beside), 0.0);
	}

	// Moves a probe out of geometry and away from surfaces, and deactivates it inside geometry or far from any surface. It
	// only uses rays that never change their directions, as a probe would not settle otherwise
	void Move(uint entry)
	{
		uint probe = ListedProbe(TraceList[entry]), count = RayCount(TraceList[entry]), first = entry * count, info = ProbeInfoRW[probe];
		float spacing = GridSpacing(ProbeGrid(info));
		uint backfaces = 0, traced = 0, backRay = 0, frontRay = 0;
		float nearestBack = 1e30, nearestFront = 1e30;
		bool near = false;
		[loop] for (uint ray = 0; ray < PlacingRays(count); ray++)
		{
			uint2 stored = Rays[first + ray];
			float range = UnpackRay(stored).w;
			if (range == 0.0)
				continue;
			traced++;
			near = near || (stored.x & RAY_WATER);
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
				near = near || InNextCell(range, RayDirection(ray, count), spacing);
			}
		}

		bool inside = backfaces * 4 > traced;
		float wanted = MinFrontfaceDistance;
		float reach = 0.45 * spacing;  // Keeps the probe in its cell
		float3 offset = UnpackOffset(ProbeOffsetRW[probe], spacing), target = offset;
		if (inside) {
			// Through the nearest back face, and a little further as distances are rounded
			target += RayDirection(backRay, count) * (nearestBack + max(0.5 * wanted, 0.01 * spacing));
			if (length(target) >= reach)
				target = offset;
		} else if (nearestFront < wanted) {
			// Away from a surface that is too close, up to the edge of the cell. Sliding along that edge would bring the probe
			// to the next surface, and from there back again
			float3 away = -RayDirection(frontRay, count);
			float along = dot(offset, away);
			float edge = sqrt(max(along * along + reach * reach - dot(offset, offset), 0.0)) - along;
			target += away * max(min(min(wanted - nearestFront, Room(first, count, away, nearestFront)), edge), 0.0);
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
		bool moving = distance(target, offset) > 0.02 * spacing;
		if (moving && (moves < PROBE_MOVES || before > 0)) {
			ProbeOffsetRW[probe] = PackOffset(target, spacing);
			updates = 0;
		}
		moves = moving ? min(moves + 1, PROBE_MOVES) : 0;

		// Probes in mid-air, away from water too, only light tall characters, smoke and effects. Below the open sky the game's
		// ambient light fills in for them. Indoors that is too bright, so there they stay active
		bool inactive = inside || (!near && HasSky());
		// The maps of a probe that wakes up are old, so it counts as a new one
		bool woken = !inactive && (info & PROBE_INACTIVE);
		if (woken)
			updates = 0;
		float shelter = 0.0;
		[branch] if (!inactive && HasSky())
			shelter = Shelter(first, count);
		ProbeInfoRW[probe] = uint(float(backfaces * PROBE_BACKFACES) / float(max(traced, 1)) + 0.5) | uint(shelter * float(PROBE_SHELTER) + 0.5) << PROBE_SHELTER_SHIFT | (inactive ? PROBE_INACTIVE : 0) | (info & PROBE_ROUGH ? PROBE_RELIT : 0) | (info & PROBE_GRID << PROBE_GRID_SHIFT) |
		                     updates << PROBE_UPDATES_SHIFT | moves << PROBE_MOVES_SHIFT | (woken ? 0 : PROBE_TRACED);
		ProbeAgeRW[probe] = 0.0;
	}
}

[numthreads(16, 1, 1)] void main(uint entry : SV_DispatchThreadID) {
	if (entry < min(RTGI::MOST_RAYS / RTGI::RayCount(TraceList[0]), TraceArguments[3]))
		RTGI::Move(entry);
}
