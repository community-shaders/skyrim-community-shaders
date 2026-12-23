#include "RTGI/Screen.hlsli"

RWStructuredBuffer<uint> BlockPixelsRW : register(u0);  // Two a block: the pixel, counted from 1, or 0 for none

groupshared uint GroupNearest;
groupshared uint GroupFarthest;

namespace RTGI
{
	// The nearest and the farthest pixel of each block: the two depth layers it most often holds
	void Select(uint2 block, uint2 pixel, uint index)
	{
		if (index == 0) {
			GroupNearest = 0xFFFFFFFF;
			GroupFarthest = 0;
		}
		GroupMemoryBarrierWithGroupSync();
		if (all(pixel < Dimensions)) {
			float depth = SceneDepthTexture[pixel];
			if (depth < 1.0) {
				// Depth in the high bits, the pixel's place in the low six
				uint key = (asuint(depth) & ~63u) | index;
				InterlockedMin(GroupNearest, key);
				InterlockedMax(GroupFarthest, key);
			}
		}
		GroupMemoryBarrierWithGroupSync();
		if (index >= 2)
			return;
		uint place = (index == 0 ? GroupNearest : GroupFarthest) & 63;
		uint2 picked = block * BLOCK + uint2(place % BLOCK, place / BLOCK);
		BlockPixelsRW[(block.y * BlocksX + block.x) * 2 + index] = GroupNearest != 0xFFFFFFFF ? picked.y * Dimensions.x + picked.x + 1 : 0;
	}
}

[numthreads(RTGI::BLOCK, RTGI::BLOCK, 1)] void main(uint3 groupID : SV_GroupID, uint3 pixel : SV_DispatchThreadID, uint index : SV_GroupIndex) {
	RTGI::Select(groupID.xy, pixel.xy, index);
}
