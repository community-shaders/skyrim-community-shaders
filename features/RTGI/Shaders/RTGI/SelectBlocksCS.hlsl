#define PROBE_USE u1
#define PROBE_REQUESTS u2
#include "RTGI/Screen.hlsli"

RWStructuredBuffer<uint> BlockPixelsRW : register(u0);  // Two a block: the pixel, counted from 1, or 0 for none

groupshared uint GroupNearest;
groupshared uint GroupFarthest;
groupshared uint GroupPicked[2];

namespace RTGI
{
	// Marks the probes that light the surface of water before what is seen, which the depth does not hold
	void MarkWater(float3 position)
	{
		float3 direction = position / max(length(position), 1e-3);
		float height = SharedData::GetWaterData(position).w - FrameBuffer::CameraPosAdjust.z;
		if (height < 0.0 && position.z < height)
			MarkProbes(position * (height / position.z) + FrameBuffer::CameraPosAdjust.xyz, float3(0.0, 0.0, 1.0), -direction, true);
	}

	// A pixel of each of the two depth layers a block most often holds. The one nearest to the block's middle, where the
	// upscaling takes it to be: at the layer's border, or by depth, the pick would jump about as the picture jitters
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
			// The pixel's place in the low six bits
			InterlockedMin(GroupPicked[layer], uint(dot(aside, aside)) << 6 | index);
		}
		GroupMemoryBarrierWithGroupSync();
		if (index >= 2)
			return;
		uint place = GroupPicked[index] & 63;
		uint2 picked = block * BLOCK + uint2(place % BLOCK, place / BLOCK);
		bool any = GroupPicked[index] != 0xFFFFFFFF;
		BlockPixelsRW[(block.y * BlocksX + block.x) * 2 + index] = any ? picked.y * Dimensions.x + picked.x + 1 : 0;
		// Says which probes the screen needs
		if (any) {
			float3 position = ScreenPosition(picked, SceneDepthTexture[picked]);
			// Its normal is not drawn yet: from the pixels beside it
			uint2 beside = picked ^ 1;
			float3 across = ScreenPosition(uint2(beside.x, picked.y), SceneDepthTexture[uint2(beside.x, picked.y)]) - position;
			float3 down = ScreenPosition(uint2(picked.x, beside.y), SceneDepthTexture[uint2(picked.x, beside.y)]) - position;
			float3 normal = cross(across, down);
			normal *= (dot(normal, position) > 0.0 ? -1.0 : 1.0) / max(length(normal), 1e-12);
			MarkProbes(position + FrameBuffer::CameraPosAdjust.xyz, normal, -normalize(position), true);
			MarkWater(position);
		}
	}
}

[numthreads(RTGI::BLOCK, RTGI::BLOCK, 1)] void main(uint3 groupID : SV_GroupID, uint3 pixel : SV_DispatchThreadID, uint index : SV_GroupIndex) {
	RTGI::Select(groupID.xy, pixel.xy, index);
}
