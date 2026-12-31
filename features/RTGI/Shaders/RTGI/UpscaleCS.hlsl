#include "RTGI/Screen.hlsli"

StructuredBuffer<RTGI::BlockSample> BlockSamples : register(t0);
RWTexture2D<float3> IrradianceRW : register(u0);
RWBuffer<uint> MissedArgumentsRW : register(u1);  // Dispatch arguments of GatherMissedCS, and the number of missed pixels in [3]
RWStructuredBuffer<uint> MissedPixelsRW : register(u2);

// Two samples from each of the 3x3 blocks
static const uint NEARBY = 18;
groupshared RTGI::BlockSample GroupSamples[NEARBY];
groupshared float3 GroupNormal[NEARBY];  // 0 for no sample
groupshared uint GroupMissed;
groupshared uint GroupFirstMissed;

namespace RTGI
{
	void LoadSample(uint2 block, uint index)
	{
		int2 last = int2(BlocksX, (Dimensions.y + BLOCK - 1) / BLOCK) - 1;
		uint place = index / 2;
		uint2 from = uint2(clamp(int2(block) + int2(place % 3, place / 3) - 1, 0, last));
		BlockSample near = BlockSamples[(from.y * BlocksX + from.x) * 2 + (index & 1)];
		GroupSamples[index] = near;
		GroupNormal[index] = any(near.position != 0.0) ? UnpackDirection(near.normal) : 0.0;
	}

	// Blends the samples of the four nearest blocks, weighted by plane distance and normal, and evaluates the result for
	// the pixel's own normal, see OpenNormal. False if none fits
	bool Upscale(uint2 pixel, uint2 inBlock, out float3 irradiance)
	{
		irradiance = 0.0;
		float3 position, normal;
		if (!LoadSurface(pixel, position, normal))
			return true;
		float3 open = OpenNormal(pixel, position, normal);
		uint2 corner = inBlock / (BLOCK / 2);
		float2 f = frac((float2(inBlock) + 0.5) / float(BLOCK) + 0.5);
		float planeScale = 1.0 / max(0.01 * length(position), 0.1);
		float weightSum = 0.0;
		float3 root = 0.0, turning = 0.0;
		[unroll] for (uint i = 0; i < 4; i++)
		{
			uint2 offset = uint2(i & 1, i >> 1);
			float2 bilinear = lerp(1.0 - f, f, float2(offset));
			float share = max(bilinear.x * bilinear.y, 1e-3);
			uint first = ((corner.y + offset.y) * 3 + corner.x + offset.x) * 2;
			[unroll] for (uint layer = 0; layer < 2; layer++)
			{
				BlockSample near = GroupSamples[first + layer];
				float plane = dot(normal, near.position - position) * planeScale;
				float facing = saturate(dot(GroupNormal[first + layer], normal));
				float weight = share * exp(-plane * plane) * facing * facing;
				root += weight * near.root;
				turning += weight * (open.x * near.slope[0] + open.y * near.slope[1] + open.z * near.slope[2]);
				weightSum += weight;
			}
		}
		float3 front = max(root + turning, 0.0) / max(weightSum, 1e-3), back = max(root - turning, 0.0) / max(weightSum, 1e-3);
		irradiance = lerp(front * front, back * back, LightFromBehind(pixel));
		return weightSum >= 1e-3;
	}
}

// Pixels that no sample fits are listed for GatherMissedCS
[numthreads(RTGI::BLOCK, RTGI::BLOCK, 1)] void main(uint2 block : SV_GroupID, uint2 pixel : SV_DispatchThreadID, uint2 inBlock : SV_GroupThreadID, uint index : SV_GroupIndex) {
	if (index < NEARBY)
		RTGI::LoadSample(block, index);
	if (index == 0)
		GroupMissed = 0;
	GroupMemoryBarrierWithGroupSync();

	bool missed = false;
	uint place = 0;
	if (all(pixel < RTGI::Dimensions)) {
		float3 irradiance;
		missed = !RTGI::Upscale(pixel, inBlock, irradiance);
		if (missed)
			InterlockedAdd(GroupMissed, 1, place);
		else
			IrradianceRW[pixel] = irradiance;
	}
	GroupMemoryBarrierWithGroupSync();

	if (index == 0 && GroupMissed != 0) {
		static const uint GATHER_GROUP = 64, MOST_GROUPS = 65535;  // The most that a dispatch may have
		uint first, before;
		InterlockedAdd(MissedArgumentsRW[3], GroupMissed, first);
		InterlockedMax(MissedArgumentsRW[0], min((first + GroupMissed + GATHER_GROUP - 1) / GATHER_GROUP, MOST_GROUPS), before);
		GroupFirstMissed = first;
	}
	GroupMemoryBarrierWithGroupSync();

	if (missed)
		MissedPixelsRW[GroupFirstMissed + place] = pixel.x | (pixel.y << 16);
}
