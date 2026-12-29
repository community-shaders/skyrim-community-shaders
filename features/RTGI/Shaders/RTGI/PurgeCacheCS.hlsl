#include "RTGI/RadianceCache.hlsli"

StructuredBuffer<uint> CacheUse : register(t0);  // Per tile: the frame in which a ray last hit it
RWStructuredBuffer<uint> CacheKeysRW : register(u0);
RWStructuredBuffer<uint> CacheStateRW : register(u1);
RWStructuredBuffer<uint> CountsRW : register(u2);

// Releases the tiles that no ray has hit for a while, and all if the scene or its light has changed. If all tiles of a bucket
// are in use, the one that has waited longest for a ray makes room for new ones, unless rays still hit all of them
[numthreads(64, 1, 1)] void main(uint bucket : SV_DispatchThreadID) {
	static const uint SET = 64, TILES = 4;  // Mirrors ScheduleProbesCS.hlsl
	uint first = bucket * RTGI::CACHE_BUCKET, tile, kept = 0, oldest = first;
	bool release[RTGI::CACHE_BUCKET];
	[loop] for (tile = first; tile < first + RTGI::CACHE_BUCKET; tile++)
	{
		bool used = CacheKeysRW[tile] && !RTGI::Restart && CacheUse[tile] >= RTGI::OldestCacheUse;
		release[tile - first] = CacheKeysRW[tile] && !used;
		kept += used ? 1 : 0;
		if (CacheUse[tile] < CacheUse[oldest])
			oldest = tile;
	}
	if (kept == RTGI::CACHE_BUCKET && CacheUse[oldest] < RTGI::OldestProbeUse) {
		release[oldest - first] = true;
		kept--;
	}
	InterlockedAdd(CountsRW[(RTGI::Frame & 1) * SET + TILES], kept);
	[loop] for (tile = first; tile < first + RTGI::CACHE_BUCKET; tile++)
	{
		[branch] if (release[tile - first])
		{
			CacheKeysRW[tile] = 0;
			[loop] for (uint i = 0; i < RTGI::CACHE_TILE; i++)
				CacheStateRW[tile * RTGI::CACHE_TILE + i] = 0;
		}
	}
}
