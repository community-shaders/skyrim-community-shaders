#include "RTGI/RadianceCache.hlsli"

StructuredBuffer<uint> CacheTiles : register(t0);  // Tiles that rays have hit in this frame
Buffer<uint> CacheArguments : register(t1);        // Their number in [7]
RWStructuredBuffer<uint> CacheIndirectRW : register(u0);
RWStructuredBuffer<uint> CacheStateRW : register(u1);

groupshared float4 GroupLight[RTGI::CACHE_CELLS];

// Averages the bounced light of a tile's cells for the coarser levels, by the number of rays behind it
[numthreads(RTGI::CACHE_SIDE, RTGI::CACHE_SIDE, 1)] void main(uint3 groupID : SV_GroupID, uint3 local : SV_GroupThreadID, uint index : SV_GroupIndex) {
	bool valid = groupID.x < CacheArguments[7];
	uint tile = valid ? CacheTiles[groupID.x] : 0;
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
