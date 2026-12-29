#define CACHE_KEYS u2
#include "RTGI/RadianceCache.hlsli"
#include "RTGI/Shading.hlsli"

StructuredBuffer<uint> TraceList : register(t11);
RWStructuredBuffer<uint2> RaysRW : register(u0);       // RayCount for each entry of the list
RWStructuredBuffer<uint2> RayCellsRW : register(u1);   // For each of them: the cell of the light at its hit, and the share of it that reaches the probe
RWStructuredBuffer<uint> CacheUseRW : register(u3);    // Per tile: the frame in which a ray last hit it
RWStructuredBuffer<uint> CacheTilesRW : register(u4);  // Tiles that were hit in this frame
RWStructuredBuffer<RTGI::CacheUpdate> CacheUpdatesRW : register(u5);
RWBuffer<uint> CacheArgumentsRW : register(u6);        // Dispatch arguments of LightCacheCS and the number of updates, then the same for UpdateCacheCS and the tiles
RWStructuredBuffer<uint> CacheStateRW : register(u7);  // See CACHE_COUNT

namespace RTGI
{
	static const uint GROUP = 64;  // Mirrors ScheduleProbesCS.hlsl

	// The cell of the cache with the light at a hit. Lists it for an update if it is new or has waited long enough
	uint FindLight(LitHit lit, float range, uint room)
	{
		static const float UPDATE_SECONDS = 0.5;
		static const uint UPDATE_GROUP = 64;  // Mirrors LightCacheCS.hlsl
		CachePlace place = PlaceInCache(lit.position, lit.normal, range);
		uint tile = ClaimTile(place);
		if (tile >= CACHE_TILES)
			return NO_CELL;
		uint cell = CacheCell(tile, place.local, 0), last, order;
		InterlockedExchange(CacheUseRW[tile], Frame, last);
		[branch] if (last != Frame)
		{
			InterlockedAdd(CacheArgumentsRW[7], 1, order);
			InterlockedAdd(CacheArgumentsRW[4], 1);
			CacheTilesRW[order] = tile;
		}
		uint state = CacheStateRW[cell], age = CellAge(state);
		[branch] if (age && (!(state & CACHE_COUNT) || float(age) * FrameTime >= UPDATE_SECONDS))
		{
			// Only one of the rays that hit the cell in this frame lists it
			uint before;
			InterlockedCompareExchange(CacheStateRW[cell], state, Frame << 8 | (state & CACHE_COUNT), before);
			[branch] if (before == state)
			{
				InterlockedAdd(CacheArgumentsRW[3], 1, order);
				[branch] if (order < MOST_CACHE_UPDATES)
				{
					CacheUpdate update;
					update.position = lit.position;
					update.normal = PackDirection(lit.normal);
					update.cell = cell;
					update.room = (room & 0xFFFF) | min(age, 0xFFFF) << 16;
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
		RayCellsRW[index] = uint2(NO_CELL, 0);
		RaysRW[index] = 0;
		if (inactive && ray >= PlacingRays(count))
			return;
		float3 origin = float3(UnpackCell(ProbeCell[probe])) * Spacing + UnpackOffset(ProbeOffset[probe]);
		float3 direction = RayDirection(ray, count);
		uint seed = Hash(probe * RAYS_PER_PROBE + ray + Hash(Frame));

		float3 radiance = 0.0, plane = -direction;
		float range;
		Hit hit;
		if (!Trace(origin, direction, RAY_LENGTH, false, seed, hit)) {
			range = MAX_RAY_DISTANCE;
			if (!dark)
				radiance = FarRadiance(direction) + EffectLight(hit) + LeakedLight(direction, RAY_LENGTH);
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
				radiance = Fogged(light, origin, direction, range);
				[branch] if (any(lit.reflected > 0.0))
				{
					// Fog also covers what the hit reflects
					float3 share = Fogged(light + lit.reflected, origin, direction, range) - radiance;
					RayCellsRW[index] = uint2(FindLight(lit, range, room), PackShare(share));
				}
				radiance += LeakedLight(direction, range);
			}
		}
		// MoveProbesCS also needs to know about water, whose surface is not the hit if the ground below is visible
		RaysRW[index] = PackRay(radiance, range, plane) | uint2(InNextCell(hit.surface, direction) ? RAY_WATER : 0, 0);
	}
}

// Each group traces rays of one probe with similar directions, so that the traversal is coherent
[numthreads(RTGI::GROUP, 1, 1)] void main(uint3 groupID : SV_GroupID, uint thread : SV_GroupIndex) {
	RTGI::GroupThread = thread;
	uint count = RTGI::RayCount(TraceList[0]), groups = count / RTGI::GROUP;
	RTGI::TraceRay(groupID.x / groups, groupID.x % groups * RTGI::GROUP + thread, count);
}
