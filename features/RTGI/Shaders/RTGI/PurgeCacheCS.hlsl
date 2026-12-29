#include "RTGI/RadianceCache.hlsli"

StructuredBuffer<uint> CacheUse : register(t0);  // Per tile: the frame in which a ray last hit it
RWStructuredBuffer<uint> CacheKeysRW : register(u0);
RWStructuredBuffer<uint> CacheStateRW : register(u1);
RWStructuredBuffer<uint> CountsRW : register(u2);

// Releases the tiles that no ray has hit for a while, and all if the scene or its light has changed
[numthreads(64, 1, 1)] void main(uint tile : SV_DispatchThreadID) {
	static const uint SET = 64, TILES = 4;  // Mirrors ScheduleProbesCS.hlsl
	if (!CacheKeysRW[tile])
		return;
	if (!RTGI::Restart && CacheUse[tile] >= RTGI::OldestCacheUse) {
		InterlockedAdd(CountsRW[(RTGI::Frame & 1) * SET + TILES], 1);
		return;
	}
	CacheKeysRW[tile] = 0;
	[loop] for (uint i = 0; i < RTGI::CACHE_TILE; i++)
		CacheStateRW[tile * RTGI::CACHE_TILE + i] = 0;
}
