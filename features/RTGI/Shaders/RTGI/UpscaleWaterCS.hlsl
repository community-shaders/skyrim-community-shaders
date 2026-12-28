#include "RTGI/WaterRays.hlsli"

// Fills in all pixels of water from the blocks that had a ray in this frame
Texture2D<float4> Samples : register(t14);
RWTexture2D<float4> ReflectedRW : register(u0);  // Linear light multiplied by its share, and 1 + that share. 0 without water

namespace RTGI
{
	float4 Upscale(uint2 pixel)
	{
		static const int REACH = 1;
		static const float WIDTH = 1.5, TOLERANCE = 4.0, TOLERANCE_SHARE = 0.01;  // Blocks, units, share of the distance
		float3 position, normal;
		if (!LoadWater(pixel, position, normal))
			return 0.0;
		float tolerance = TOLERANCE + TOLERANCE_SHARE * length(position);
		int2 center = int2(pixel / WATER_BLOCK), blocks = int2((Dimensions + WATER_BLOCK - 1) / WATER_BLOCK);
		float4 sum = 0.0;
		float weightSum = 0.0;
		[loop] for (int y = -REACH; y <= REACH; y++)
			[loop] for (int x = -REACH; x <= REACH; x++)
		{
			int2 block = center + int2(x, y);
			if (any(block < 0) || any(block >= blocks) || !HasRay(block))
				continue;
			uint2 from = RayPixel(block);
			float2 away = max(1.0 - abs(float2(from) - float2(pixel)) / (WIDTH * float(WATER_BLOCK)), 0.0);
			float weight = away.x * away.y;
			if (weight <= 0.0)
				continue;
			// Only from the same water, which is flat
			float4 light = Samples[block];
			if (light.a < 0.0 || abs(dot(ScreenPosition(from, SceneDepthTexture[from]) - position, normal)) > tolerance)
				continue;
			sum += weight * light;
			weightSum += weight;
		}
		// Narrow strips of water may have no ray nearby. Water.hlsl then uses the probes
		return weightSum > 0.0 ? float4(sum.rgb, weightSum + sum.a) / weightSum : 0.0;
	}
}

[numthreads(8, 8, 1)] void main(uint2 pixel : SV_DispatchThreadID) {
	if (all(pixel < RTGI::Dimensions))
		ReflectedRW[pixel] = RTGI::Upscale(pixel);
}
