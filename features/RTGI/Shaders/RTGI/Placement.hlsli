#ifndef __RTGI_PLACEMENT_HLSLI__
#define __RTGI_PLACEMENT_HLSLI__

#include "RTGI/Common.hlsli"

// The rays that place the probe of a group. All threads load or trace them at once, and one evaluates them
groupshared float GroupRanges[RTGI::FEW_RAYS];  // Negative for back faces, 0 without a ray
groupshared float3 GroupTowards[RTGI::FEW_RAYS];

namespace RTGI
{
	// How far a probe can move in a direction, away from a surface at a distance of nearest: to the middle of a gap, and
	// half way to any surface beside its path. The direction itself is not traced, and close to a corner the ray next to it
	// may miss a wall
	float Room(uint rays, float3 direction, float nearest)
	{
		float closest = 0.0, ahead = 0.0, beside = 1e30;
		[loop] for (uint ray = 0; ray < rays; ray++)
		{
			float along = dot(GroupTowards[ray], direction), range = abs(GroupRanges[ray]);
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

	// Where a probe belongs, seen from its present offset: out of geometry and away from surfaces. backfaces is the number of
	// rays that met one, out of traced
	float3 WantedOffset(uint rays, float3 offset, float spacing, out uint backfaces, out uint traced)
	{
		uint backRay = 0, frontRay = 0;
		float nearestBack = 1e30, nearestFront = 1e30;
		backfaces = traced = 0;
		[loop] for (uint ray = 0; ray < rays; ray++)
		{
			float range = GroupRanges[ray];
			if (range == 0.0)
				continue;
			traced++;
			if (range < 0.0) {
				backfaces++;
				if (-range < nearestBack) {
					nearestBack = -range;
					backRay = ray;
				}
			} else if (range < nearestFront) {
				nearestFront = range;
				frontRay = ray;
			}
		}

		float wanted = MinFrontfaceDistance;
		float reach = 0.45 * spacing;  // Keeps the probe in its cell
		float3 target = offset;
		if (backfaces * 4 > traced) {
			// Through the nearest back face, and a little further as distances are rounded
			target += GroupTowards[backRay] * (nearestBack + max(0.5 * wanted, 0.01 * spacing));
			if (length(target) >= reach)
				target = offset;
		} else if (nearestFront < wanted) {
			// Away from a surface that is too close, up to the edge of the cell. Sliding along that edge would bring the probe
			// to the next surface, and from there back again
			float3 away = -GroupTowards[frontRay];
			float along = dot(offset, away);
			float edge = sqrt(max(along * along + reach * reach - dot(offset, offset), 0.0)) - along;
			target += away * max(min(min(wanted - nearestFront, Room(rays, away, nearestFront)), edge), 0.0);
		} else {
			// Back towards the grid point if there is enough room
			float moved = length(offset);
			if (moved > 0.0)
				target -= offset / moved * min(nearestFront - wanted, moved);
		}
		return target;
	}

	// Whether the way to a new offset is long enough to count as a move
	bool Moves(float3 offset, float3 target, float spacing)
	{
		return distance(target, offset) > 0.02 * spacing;
	}
}

#endif  // __RTGI_PLACEMENT_HLSLI__
