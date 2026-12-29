#include "RTGI/RadianceCache.hlsli"

StructuredBuffer<uint> CacheLit : register(t0);  // Slots of the tiles with cells that were lit in this frame
Buffer<uint> CacheArguments : register(t1);      // Their number in [7]
RWStructuredBuffer<uint> CacheIndirectRW : register(u0);
RWStructuredBuffer<uint> CacheStateRW : register(u1);
RWStructuredBuffer<RTGI::CacheSlot> CacheSlotsRW : register(u2);

static const uint TILES = 16;  // In a group. Mirrors TraceProbesCS.hlsl
groupshared float4 GroupLight[RTGI::CACHE_CELLS * TILES];

// Averages the bounced light of a tile's cells for the coarser levels, by the number of rays behind it, and clears the bits of
// the cells that were lit
[numthreads(RTGI::CACHE_SIDE, RTGI::CACHE_SIDE, TILES)] void main(uint3 groupID : SV_GroupID, uint3 local : SV_GroupThreadID, uint index : SV_GroupIndex) {
	uint entry = groupID.x * TILES + local.z, tile = 0;
	[branch] if (entry < CacheArguments[7])
	{
		uint slot = CacheLit[entry];
		tile = CacheSlotsRW[slot].tile;
		if (all(local.xy == 0))
			CacheSlotsRW[slot].listed = 0;
	}
	bool valid = tile--;
	float4 light = 0.0;
	[branch] if (valid)
	{
		uint cell = RTGI::CacheCell(tile, local.xy, 0);
		light.w = float(CacheStateRW[cell] & RTGI::CACHE_COUNT);
		light.rgb = RTGI::UnpackRadiance(CacheIndirectRW[cell]) * light.w;
	}
	GroupLight[index] = light;
	[unroll] for (uint level = 1; level < RTGI::CACHE_LEVELS; level++)
	{
		GroupMemoryBarrierWithGroupSync();
		uint offset = 1u << (level - 1);
		if (valid && all((local.xy & ((1u << level) - 1)) == 0)) {
			light = GroupLight[index] + GroupLight[index + offset] + GroupLight[index + offset * RTGI::CACHE_SIDE] + GroupLight[index + offset * (RTGI::CACHE_SIDE + 1)];
			GroupLight[index] = light;
			uint cell = RTGI::CacheCell(tile, local.xy, level);
			CacheIndirectRW[cell] = RTGI::PackRadiance(light.rgb / max(light.w, 1.0));
			CacheStateRW[cell] = uint(min(light.w, float(RTGI::CACHE_COUNT)));
		}
	}
}
