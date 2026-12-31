#include "RTGI/RadianceCache.hlsli"
#include "RTGI/Shading.hlsli"

StructuredBuffer<uint> TraceList : register(t11);
StructuredBuffer<uint> CacheState : register(t38);    // See CACHE_COUNT
RWStructuredBuffer<uint2> RaysRW : register(u0);      // RayCount for each entry of the list
RWStructuredBuffer<uint2> RayCellsRW : register(u1);  // For each of them: the cell of the light at its hit, and the share of it that reaches the probe
RWStructuredBuffer<RTGI::CacheSlot> CacheSlotsRW : register(u2);
RWStructuredBuffer<uint> CacheFreeRW : register(u3);  // Number of free tiles, then the tiles
RWStructuredBuffer<uint> CacheLitRW : register(u4);   // Slots of the tiles with cells to light in this frame
RWStructuredBuffer<RTGI::CacheUpdate> CacheUpdatesRW : register(u5);
RWStructuredBuffer<uint2> ShownRaysRW : register(u7);  // For each ray, for the reflections: the share in RayCellsRW, but of what the hit shows, and the ray's light without what leaks through
RWBuffer<uint> CacheArgumentsRW : register(u6);        // Dispatch arguments of LightCacheCS and the number of updates, then the same for UpdateCacheCS and the tiles

namespace RTGI
{
	static const uint GROUP = 64;  // Mirrors ScheduleProbesCS.hlsl

	// Takes a tile from the pool for a slot, if any is left. PurgeCacheCS.hlsl releases slots without one
	void TakeTile(uint slot)
	{
		uint before, now;
		InterlockedAdd(CacheFreeRW[0], uint(-1), before);
		if (int(before) > 0)
			CacheSlotsRW[slot].tile = CacheFreeRW[before] + 1;
		else
			InterlockedAdd(CacheFreeRW[0], 1, now);
	}

	// The slot of a place, which is claimed if there is none yet. CACHE_SLOTS if its bucket is full, which
	// is rare. PurgeCacheCS.hlsl then frees a slot of it for the next turn, unless rays still hit all of them
	uint ClaimSlot(CachePlace place)
	{
		uint first = place.bucket * CACHE_BUCKET, i, before;
		// Released slots leave gaps, so all are searched before a free one is taken
		[loop] for (i = first; i < first + CACHE_BUCKET; i++)
		{
			if (CacheSlotsRW[i].key == place.key)
				return i;
		}
		[loop] for (i = first; i < first + CACHE_BUCKET; i++)
		{
			InterlockedCompareExchange(CacheSlotsRW[i].key, 0, place.key, before);
			if (before == 0)
				TakeTile(i);
			if (before == 0 || before == place.key)
				return i;
		}
		return CACHE_SLOTS;
	}

	// The cell of the cache with the light at a hit. Lists it for an update if it has waited long enough. Cells with few samples
	// do not wait, so that the light of a new place settles within its probes' first updates
	uint FindLight(LitHit lit, float range, uint room)
	{
		static const float UPDATE_SECONDS = 0.5;
		static const uint FEW_SAMPLES = 4;
		static const uint UPDATE_GROUP = 64;  // Mirrors LightCacheCS.hlsl
		static const uint TILE_GROUP = 16;    // Mirrors UpdateCacheCS.hlsl
		float level = CellLevel(lit.position);
		CachePlace place = PlaceInCache(lit.position, lit.normal, level, ShortRay(range, level));
		uint slot = ClaimSlot(place);
		if (slot >= CACHE_SLOTS)
			return NO_CELL;
		CacheSlotsRW[slot].use = Frame;
		// If another ray claims the slot at the same time, its tile may still be missing here. All cells of a new tile are due
		uint cell = SlotCell(slot, place.local), tile = CacheSlotsRW[slot].tile, order;
		uint state = tile ? CacheState[CacheCell(tile - 1, place.local, 0)] : 0, age = tile ? CellAge(state) : 1;
		[branch] if (age && ((state & CACHE_COUNT) < FEW_SAMPLES * uint(COUNT_STEPS) || float(age) >= UPDATE_SECONDS * CACHE_CLOCK))
		{
			// Only one of the rays that hit the cell in this frame lists it
			uint before, bit = 1u << (cell % CACHE_CELLS);
			InterlockedOr(CacheSlotsRW[slot].listed, bit, before);
			[branch] if (!(before & bit))
			{
				[branch] if (!before)
				{
					InterlockedAdd(CacheArgumentsRW[7], 1, order);
					[branch] if (order < CACHE_SLOTS)
					{
						InterlockedMax(CacheArgumentsRW[4], order / TILE_GROUP + 1);
						CacheLitRW[order] = slot;
					}
				}
				InterlockedAdd(CacheArgumentsRW[3], 1, order);
				[branch] if (order < MOST_CACHE_UPDATES)
				{
					CacheUpdate update;
					update.position = lit.position;
					update.normal = PackDirection(lit.normal);
					update.cell = cell;
					update.room = (room & 0xFFFF) | (ShortRay(range, level + 1.0) ? 1 << 16 : 0) | (ShortRay(range, level - 1.0) ? 1 << 17 : 0) | min(age, 0x3FFF) << 18;
					CacheUpdatesRW[order] = update;
					InterlockedMax(CacheArgumentsRW[0], order / UPDATE_GROUP + 1);
				}
			}
		}
		return cell;
	}

	void TraceRay(uint entry, uint ray, uint count)
	{
		uint probe = ListedProbe(TraceList[entry]), index = entry * count + ray;
		// Rays without light only tell where a probe is placed. An inactive one still notices when a surface comes near
		bool inactive = ProbeInfo[probe] & PROBE_INACTIVE, dark = inactive || ray < FirstLight(count);
		float spacing = GridSpacing(ProbeGrid(ProbeInfo[probe]));
		RayCellsRW[index] = uint2(NO_CELL, 0);
		RaysRW[index] = 0;
		ShownRaysRW[index] = 0;
		if (inactive && ray >= PlacingRays(count))
			return;
		float3 origin = float3(UnpackCell(ProbeCell[probe])) * spacing + UnpackOffset(ProbeOffset[probe], spacing);
		float3 direction = RayDirection(ray, count);
		uint seed = Hash(probe * RAYS_PER_PROBE + ray + Hash(Frame));
		// Alpha tested triangles are hit or missed by all rays alike, whatever the frame and the probe. Otherwise a probe among
		// leaves would find another surface with each update, change its light, and move or fall asleep and wake up again
		static const uint COVERAGE_SEED = 0;

		float3 radiance = 0.0, leaked = 0.0, plane = -direction;
		uint shown = 0;
		float range;
		Hit hit;
		// What moves does not place a probe. Otherwise a banner beside it would push it to and fro, and its light would change
		// each time. A probe that a door passes through also keeps the light of the place without it
		bool found, near = false;
		[loop] for (uint tries = 0; tries < 2; tries++)
		{
			found = Trace(origin, direction, RAY_LENGTH, false, COVERAGE_SEED, hit);
			if (!found || hit.instance >= MOST_MOVING || !(dark || IsInside(hit)))
				break;
			near = InNextCell(hit.range, direction, spacing);
			SceneRoot = STILL_ROOT;
		}
		near = near || InNextCell(hit.surface, direction, spacing);
		if (!found) {
			range = MAX_RAY_DISTANCE;
			if (!dark) {
				radiance = FarRadiance(direction) + EffectLight(hit);
				leaked = LeakedLight(direction, RAY_LENGTH);
			}
		} else if (IsInside(hit)) {
			// A probe exactly on a floor hits its back at distance 0, which must stay negative
			range = -max(hit.range, 1e-3);
		} else {
			range = min(hit.range, 0.98 * MAX_RAY_DISTANCE);  // Longer means the sky, see Missed
			[branch] if (!dark)
			{
				plane = HitPlane(hit, direction);
				float3 normal = HitNormal(hit);
				float3 albedo = HitAlbedo(hit, normal);
				uint room = RoomOf(hit.instance);
				LitHit lit = LightHit(hit, origin + direction * range, hit.frontFace ? normal : -normal, albedo, HitGlow(hit, albedo), -direction, room, seed, false);
				float3 light = lit.light + EffectLight(hit);
				Air air = AirAlong(origin, direction, range);
				radiance = Through(air, light);
				[branch] if (any(lit.reflected > 0.0))
				{
					// Fog also covers what the hit reflects
					float3 share = Through(air, light + lit.reflected) - radiance;
					RayCellsRW[index] = uint2(FindLight(lit, range, room), PackShare(share));
					shown = PackShare(Through(air, light + lit.reflected * WithoutBoost(albedo)) - radiance);
				}
				leaked = LeakedLight(direction, range);
			}
		}
		ShownRaysRW[index] = uint2(shown, PackRadiance(radiance));
		// MoveProbesCS also needs to know about water, whose surface is not the hit if the ground below is visible
		RaysRW[index] = PackRay(radiance + leaked, range, plane) | uint2(near ? RAY_NEAR : 0, 0);
	}
}

// Each group traces rays of one probe with similar directions, so that the traversal is coherent
[numthreads(RTGI::GROUP, 1, 1)] void main(uint3 groupID : SV_GroupID, uint thread : SV_GroupIndex) {
	RTGI::GroupThread = thread;
	uint count = RTGI::RayCount(TraceList[0]), groups = count / RTGI::GROUP;
	RTGI::TraceRay(groupID.x / groups, groupID.x % groups * RTGI::GROUP + thread, count);
}
