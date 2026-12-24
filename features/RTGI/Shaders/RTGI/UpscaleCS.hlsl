#include "RTGI/Resources.hlsli"
#include "RTGI/Screen.hlsli"

ORG_HEADER_SRV(StructuredBuffer<float4>, BlockSamples, 0)
ORG_HEADER_UAV(RWTexture2D<float3>, IrradianceRW, 0)
ORG_HEADER_UAV(RWStructuredBuffer<uint>, MissedArgumentsRW, 1)  // The groups that gather the missed pixels, and their count
ORG_HEADER_UAV(RWStructuredBuffer<uint>, MissedPixelsRW, 2)

// The samples of the block and of its neighbours, two each
static const uint NEARBY = 18;
groupshared float4 GroupIrradiance[NEARBY];
groupshared float3 GroupPosition[NEARBY];
groupshared float3 GroupNormal[NEARBY];
groupshared uint GroupMissed;
groupshared uint GroupFirstMissed;

namespace RTGI
{
	void LoadSample(uint2 block, uint index)
	{
		int2 last = int2(BlocksX, (Dimensions.y + BLOCK - 1) / BLOCK) - 1;
		uint place = index / 2;
		uint2 from = uint2(clamp(int2(block) + int2(place % 3, place / 3) - 1, 0, last));
		uint first = ((from.y * BlocksX + from.x) * 2 + (index & 1)) * 2;
		float4 geometry = BlockSamples[first + 1];
		GroupIrradiance[index] = BlockSamples[first];
		GroupPosition[index] = geometry.xyz;
		GroupNormal[index] = UnpackDirection(asuint(geometry.w));
	}

	// Blends the samples of the four blocks around a pixel by how near they lie to its plane and how alike their
	// normals are. False if none fits
	bool Upscale(uint2 pixel, uint2 inBlock, out float3 irradiance)
	{
		irradiance = 0.0;
		float3 position, normal;
		if (!LoadSurface(pixel, position, normal))
			return true;
		uint2 corner = inBlock / (BLOCK / 2);
		float2 f = frac((float2(inBlock) + 0.5) / float(BLOCK) + 0.5);
		float planeScale = 1.0 / max(0.01 * length(position), 0.1);
		float weightSum = 0.0;
		[unroll] for (uint i = 0; i < 4; i++)
		{
			uint2 offset = uint2(i & 1, i >> 1);
			float2 bilinear = lerp(1.0 - f, f, float2(offset));
			float share = max(bilinear.x * bilinear.y, 1e-3);
			uint first = ((corner.y + offset.y) * 3 + corner.x + offset.x) * 2;
			[unroll] for (uint layer = 0; layer < 2; layer++)
			{
				float4 light = GroupIrradiance[first + layer];
				float plane = dot(normal, GroupPosition[first + layer] - position) * planeScale;
				float facing = saturate(dot(GroupNormal[first + layer], normal));
				facing *= facing;
				facing *= facing;
				float weight = light.w * share * exp(-plane * plane) * facing * facing;
				irradiance += weight * light.rgb;
				weightSum += weight;
			}
		}
		irradiance /= max(weightSum, 1e-3);
		return weightSum >= 1e-3;
	}
}

// Pixels that no sample fits are listed, to gather for themselves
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
		static const uint GATHER_GROUP = 64;
		uint first, before;
		InterlockedAdd(MissedArgumentsRW[3], GroupMissed, first);
		InterlockedMax(MissedArgumentsRW[0], (first + GroupMissed + GATHER_GROUP - 1) / GATHER_GROUP, before);
		GroupFirstMissed = first;
	}
	GroupMemoryBarrierWithGroupSync();

	if (missed)
		MissedPixelsRW[GroupFirstMissed + place] = pixel.x | (pixel.y << 16);
}
