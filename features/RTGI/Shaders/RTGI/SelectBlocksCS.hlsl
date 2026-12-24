#include "RTGI/Resources.hlsli"
#define PROBE_USE
#include "RTGI/Screen.hlsli"

ORG_HEADER_UAV(RWStructuredBuffer<uint>, BlockPixelsRW, 0)  // Two a block: the pixel, counted from 1, or 0 for none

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
		bool any = GroupNearest != 0xFFFFFFFF;
		BlockPixelsRW[(block.y * BlocksX + block.x) * 2 + index] = any ? picked.y * Dimensions.x + picked.x + 1 : 0;
		// A sixteenth of the blocks a frame says which probes the screen needs
		if (any && ((block.x & 3) | (block.y & 3) << 2) == (Frame & 15)) {
			float3 position = ScreenPosition(picked, SceneDepthTexture[picked]);
			// Its normal is not drawn yet: from the pixels beside it
			uint2 beside = picked ^ 1;
			float3 across = ScreenPosition(uint2(beside.x, picked.y), SceneDepthTexture[uint2(beside.x, picked.y)]) - position;
			float3 down = ScreenPosition(uint2(picked.x, beside.y), SceneDepthTexture[uint2(picked.x, beside.y)]) - position;
			float3 normal = cross(across, down);
			normal *= (dot(normal, position) > 0.0 ? -1.0 : 1.0) / max(length(normal), 1e-12);
			MarkProbes(position + FrameBuffer::CameraPosAdjust.xyz, normal, -normalize(position), true);
		}
	}
}

[numthreads(RTGI::BLOCK, RTGI::BLOCK, 1)] void main(uint3 groupID : SV_GroupID, uint3 pixel : SV_DispatchThreadID, uint index : SV_GroupIndex) {
	RTGI::Select(groupID.xy, pixel.xy, index);
}
