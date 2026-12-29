#include "RTGI/RadianceCache.hlsli"

RWStructuredBuffer<RTGI::CacheSlot> CacheSlotsRW : register(u0);
RWStructuredBuffer<uint> CacheStateRW : register(u1);
RWStructuredBuffer<uint> CountsRW : register(u2);
RWStructuredBuffer<uint> CacheFreeRW : register(u3);  // Number of free tiles, then the tiles

// Releases the tiles that no ray has hit for a while, and all if the scene or its light has changed. If few are left in the
// pool, they are released earlier. If all slots of a bucket are in use, the one that has waited longest for a ray makes room
// for new ones, unless rays still hit all of them. Each frame takes care of a share of the buckets
[numthreads(64, 1, 1)] void main(uint index : SV_DispatchThreadID) {
	static const uint SET = 64, TILES = 4;  // Mirrors ScheduleProbesCS.hlsl
	static const uint FEW_LEFT = RTGI::CACHE_TILES / 16;
	uint bucket = index + (RTGI::Restart ? 0 : RTGI::Frame % RTGI::PURGE_FRAMES * (RTGI::CACHE_BUCKETS / RTGI::PURGE_FRAMES));
	uint first = bucket * RTGI::CACHE_BUCKET, slot, kept = 0, oldest = first;
	uint oldestUse = CacheFreeRW[0] < FEW_LEFT ? RTGI::OldestProbeUse : RTGI::OldestCacheUse;
	bool release[RTGI::CACHE_BUCKET];
	[loop] for (slot = first; slot < first + RTGI::CACHE_BUCKET; slot++)
	{
		RTGI::CacheSlot entry = CacheSlotsRW[slot];
		bool used = entry.key && entry.tile && !RTGI::Restart && entry.use >= oldestUse;
		release[slot - first] = entry.key && !used;
		kept += used ? 1 : 0;
		if (entry.use < CacheSlotsRW[oldest].use)
			oldest = slot;
	}
	if (kept == RTGI::CACHE_BUCKET && CacheSlotsRW[oldest].use < RTGI::OldestProbeUse) {
		release[oldest - first] = true;
	}
	if (index == 0)
		CountsRW[(RTGI::Frame & 1) * SET + TILES] = RTGI::CACHE_TILES - CacheFreeRW[0];
	[loop] for (slot = first; slot < first + RTGI::CACHE_BUCKET; slot++)
	{
		[branch] if (release[slot - first])
		{
			uint tile = CacheSlotsRW[slot].tile;
			CacheSlotsRW[slot] = (RTGI::CacheSlot)0;
			[branch] if (tile)
			{
				[loop] for (uint i = 0; i < RTGI::CACHE_TILE; i++)
					CacheStateRW[(tile - 1) * RTGI::CACHE_TILE + i] = 0;
				uint before;
				InterlockedAdd(CacheFreeRW[0], 1, before);
				CacheFreeRW[before + 1] = tile - 1;
			}
		}
	}
}
