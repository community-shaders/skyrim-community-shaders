#include "RTGI/RadianceCache.hlsli"

StructuredBuffer<uint> CacheLit : register(t0);  // Slots of the tiles with cells that were lit in this frame
Buffer<uint> CacheArguments : register(t1);      // Their number in [7]
RWStructuredBuffer<uint> CacheIndirectRW : register(u0);
RWStructuredBuffer<uint> CacheStateRW : register(u1);
RWStructuredBuffer<RTGI::CacheSlot> CacheSlotsRW : register(u2);

// Averages the bounced light of a tile's cells, by the number of rays behind it, and clears the bits of the cells that were lit
[numthreads(64, 1, 1)] void main(uint entry : SV_DispatchThreadID) {
	if (entry >= CacheArguments[7])
		return;
	uint slot = CacheLit[entry], tile = CacheSlotsRW[slot].tile;
	CacheSlotsRW[slot].listed = 0;
	[branch] if (tile)
	{
		uint mean = RTGI::TileCell(tile - 1);
		float4 light = 0.0;
		[unroll] for (uint cell = mean - RTGI::CACHE_CELLS; cell < mean; cell++)
		{
			float count = float(CacheStateRW[cell] & RTGI::CACHE_COUNT);
			light += float4(RTGI::UnpackRadiance(CacheIndirectRW[cell]), 1.0) * count;
		}
		CacheIndirectRW[mean] = RTGI::PackRadiance(light.rgb / max(light.w, 1.0));
		CacheStateRW[mean] = uint(min(light.w, float(RTGI::CACHE_COUNT)));
	}
}
