#define PROBE_USE u1
#define PROBE_REQUESTS u2
#define PROBE_REQUEST_COUNT u3
#define PROBE_TABLE u4
#include "RTGI/Screen.hlsli"

RWStructuredBuffer<uint> BlockPixelsRW : register(u0);  // Two per block: pixel index + 1, or 0 for none

groupshared uint GroupNearest;
groupshared uint GroupFarthest;
groupshared uint GroupPicked[2];

namespace RTGI
{
	// Marks a probe for a water surface in front of the pixel, which is not in the depth buffer yet
	void MarkWater(float3 position, uint i)
	{
		float3 direction = position / max(length(position), 1e-3);
		float height = SharedData::GetWaterData(position).w - FrameBuffer::CameraPosAdjust.z;
		if (height < 0.0 && position.z < height)
			MarkProbe(position * (height / position.z) + FrameBuffer::CameraPosAdjust.xyz, float3(0.0, 0.0, 1.0), -direction, i);
	}

	// Splits a block into a near and a far depth layer and picks the pixel of each that is closest to the block's centre,
	// where the upscaling assumes the samples to be. Other choices would change from frame to frame with the TAA jitter
	void Select(uint2 block, uint2 pixel, uint index)
	{
		if (index == 0) {
			GroupNearest = 0xFFFFFFFF;
			GroupFarthest = 0;
			GroupPicked[0] = GroupPicked[1] = 0xFFFFFFFF;
		}
		GroupMemoryBarrierWithGroupSync();
		float depth = all(pixel < Dimensions) ? SceneDepthTexture[pixel] : 1.0;
		bool drawn = depth < 1.0;
		float range = drawn ? SharedData::GetScreenDepth(depth) : 0.0;
		if (drawn) {
			InterlockedMin(GroupNearest, asuint(range));
			InterlockedMax(GroupFarthest, asuint(range));
		}
		GroupMemoryBarrierWithGroupSync();
		if (drawn) {
			int2 aside = int2(pixel % BLOCK) * 2 - int(BLOCK - 1);
			uint layer = range > sqrt(asfloat(GroupNearest) * asfloat(GroupFarthest)) ? 1 : 0;
			// Pixel index in the low six bits
			InterlockedMin(GroupPicked[layer], uint(dot(aside, aside)) << 6 | index);
		}
		GroupMemoryBarrierWithGroupSync();
		// Half of the threads take care of each picked pixel: one stores it, and each marks one of the probes that light it, or
		// one of those for the water in front of it
		uint chosen = index & 1, mark = index >> 1, place = GroupPicked[chosen] & 63;
		uint2 picked = block * BLOCK + uint2(place % BLOCK, place / BLOCK);
		bool found = GroupPicked[chosen] != 0xFFFFFFFF;
		if (mark == 0)
			BlockPixelsRW[(block.y * BlocksX + block.x) * 2 + chosen] = found ? picked.y * Dimensions.x + picked.x + 1 : 0;
		[branch] if (found)
		{
			float3 position, normal;
			LoadSurface(picked, position, normal);
			[branch] if (mark < MARKS)
				MarkProbe(position + FrameBuffer::CameraPosAdjust.xyz, normal, -normalize(position), mark);
			else MarkWater(position, mark - MARKS);
		}
	}
}

[numthreads(RTGI::BLOCK, RTGI::BLOCK, 1)] void main(uint3 groupID : SV_GroupID, uint3 pixel : SV_DispatchThreadID, uint index : SV_GroupIndex) {
	RTGI::Select(groupID.xy, pixel.xy, index);
}
