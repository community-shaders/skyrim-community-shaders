#ifndef PHYSICAL_SKY_CLOUD_BLUR_HLSLI
#define PHYSICAL_SKY_CLOUD_BLUR_HLSLI

ORG_HEADER_SRV(Texture2D<float>, TexCloudResultTr, 29)
ORG_HEADER_SRV(Texture2D<float4>, TexCloudResultLum, 30)
ORG_HEADER_SRV(Texture2D<float4>, TexCloudResultAux, 31)
ORG_HEADER_UAV(RWTexture2D<float>, RWTexFilteredTr, 3)
ORG_HEADER_UAV(RWTexture2D<float4>, RWTexFilteredLum, 4)
ORG_HEADER_UAV(RWTexture2D<float4>, RWTexFilteredAux, 5)

[numthreads(8, 8, 1)] void filterCloudWideFast(uint2 pixel : SV_DispatchThreadID) {
	const int2 maximum = int2(VolumetricCloudBuffer[0].activeFrameDim) - 1;
	if (any(int2(pixel) > maximum))
		return;
	uint2 dimensions;
	TexCloudResultTr.GetDimensions(dimensions.x, dimensions.y);
	const float4 metadata = TexCloudResultAux[pixel];
	const float falloff = 1.0 - saturate(abs(metadata.x - 1.0) / 6.0);
	const float radius = (pow(falloff, 4.0) * 0.67 + 0.33) * 2.0;
	float4 color = 0.0;
	float transmittance = 0.0;
	float weight = 0.0;
	[unroll] for (uint i = 0u; i < 4u; ++i)
	{
		const float2 offset = (float2(i & 1u, i >> 1u) * 2.0 - 1.0) * radius;
		const float2 position = clamp(float2(pixel) + offset, 0.0, float2(maximum));
		const float2 uv = (position + 0.5) / dimensions;
		// Opposite depth discontinuities can average to the center depth.
		const float4 sceneDepths = TexCloudResultAux.GatherGreen(TransmittanceSampler, uv);
		[branch] if (all(abs(sceneDepths - metadata.y) <= 0.064))
		{
			transmittance += TexCloudResultTr.SampleLevel(TransmittanceSampler, uv, 0);
			color += TexCloudResultLum.SampleLevel(TransmittanceSampler, uv, 0);
			weight += 1.0;
		}
		else
		{
			const int2 base = int2(position);
			const float2 fraction = position - base;
			[unroll] for (uint tap = 0u; tap < 4u; ++tap)
			{
				const int2 corner = int2(tap & 1u, tap >> 1u);
				const float2 axisWeight = lerp(1.0 - fraction, fraction, corner);
				const float tapWeight = axisWeight.x * axisWeight.y;
				const int2 samplePixel = min(base + corner, maximum);
				if (tapWeight > 0.0 && abs(TexCloudResultAux[samplePixel].y - metadata.y) <= 0.064) {
					transmittance += TexCloudResultTr[samplePixel] * tapWeight;
					color += TexCloudResultLum[samplePixel] * tapWeight;
					weight += tapWeight;
				}
			}
		}
	}
	RWTexFilteredTr[pixel] = weight > 0.0 ? transmittance / weight : TexCloudResultTr[pixel];
	RWTexFilteredLum[pixel] = weight > 0.0 ? color / weight : TexCloudResultLum[pixel];
	RWTexFilteredAux[pixel] = metadata;
}

#ifndef CLOUD_BLUR_RADIUS
#	define CLOUD_BLUR_RADIUS 1
#endif
// Nine texels are cheaper to read from the textures, 25 from groupshared memory.
#if CLOUD_BLUR_RADIUS == 1
#	define CLOUD_FILTER_DEPTH(a_offset) TexCloudResultAux[clamp(int2(pixel) + a_offset, 0, maximum)].y
#	define CLOUD_FILTER_TR(a_offset) TexCloudResultTr[clamp(int2(pixel) + a_offset, 0, maximum)]
#	define CLOUD_FILTER_LUM(a_offset) TexCloudResultLum[clamp(int2(pixel) + a_offset, 0, maximum)]
#else
static const uint CloudFilterWidth = 8u + 2u * CLOUD_BLUR_RADIUS;
static const uint CloudFilterCount = CloudFilterWidth * CloudFilterWidth;
groupshared float CloudFilterTr[CloudFilterCount];
groupshared float4 CloudFilterLum[CloudFilterCount];
groupshared float CloudFilterDepth[CloudFilterCount];
#	define CLOUD_FILTER_INDEX(a_offset) uint(int(center) + (a_offset).y * int(CloudFilterWidth) + (a_offset).x)
#	define CLOUD_FILTER_DEPTH(a_offset) CloudFilterDepth[CLOUD_FILTER_INDEX(a_offset)]
#	define CLOUD_FILTER_TR(a_offset) CloudFilterTr[CLOUD_FILTER_INDEX(a_offset)]
#	define CLOUD_FILTER_LUM(a_offset) CloudFilterLum[CLOUD_FILTER_INDEX(a_offset)]
#endif

[numthreads(8, 8, 1)] void filterCloud(uint2 pixel : SV_DispatchThreadID, uint2 thread : SV_GroupThreadID, uint lane : SV_GroupIndex)
{
	const VolumetricCloudData info = VolumetricCloudBuffer[0];
	const int2 maximum = int2(info.activeFrameDim) - 1;
#if CLOUD_BLUR_RADIUS != 1
	const int2 origin = int2(pixel - thread) - CLOUD_BLUR_RADIUS;
	[unroll] for (uint load = 0u; load < (CloudFilterCount + 63u) / 64u; ++load)
	{
		const uint index = lane + load * 64u;
		if (index >= CloudFilterCount)
			continue;
		const int2 samplePixel = clamp(origin + int2(index % CloudFilterWidth, index / CloudFilterWidth), 0, maximum);
		CloudFilterTr[index] = TexCloudResultTr[samplePixel];
		CloudFilterLum[index] = TexCloudResultLum[samplePixel];
		CloudFilterDepth[index] = TexCloudResultAux[samplePixel].y;
	}
	GroupMemoryBarrierWithGroupSync();
	const uint center = (thread.y + CLOUD_BLUR_RADIUS) * CloudFilterWidth + thread.x + CLOUD_BLUR_RADIUS;
#endif
	if (any(pixel >= uint2(info.activeFrameDim)))
		return;
	const float4 metadata = TexCloudResultAux[pixel];
	const float falloff = 1.0 - saturate(abs(metadata.x - 1.0) / 6.0);
	const float radius = (pow(falloff, 4.0) * 0.67 + 0.33) * CLOUD_BLUR_RADIUS;
	float4 color = 0.0;
	float transmittance = 0.0;
	float2 transmittanceRange = float2(1, 0);
	float weightSum = 0.0;
	[unroll] for (int y = -CLOUD_BLUR_RADIUS; y <= CLOUD_BLUR_RADIUS; ++y)
	{
		[unroll] for (int x = -CLOUD_BLUR_RADIUS; x <= CLOUD_BLUR_RADIUS; ++x)
		{
			const float sceneDepth = CLOUD_FILTER_DEPTH(int2(x, y));
			if (abs(sceneDepth - metadata.y) > 0.064)
				continue;
#if CLOUD_BLUR_RADIUS == 1
			const float weight = (x == 0 ? 1.0 - radius : radius * 0.5) * (y == 0 ? 1.0 - radius : radius * 0.5);
#else
			// Expand the four bilinear samples at (+/-radius, +/-radius) into
			// texel weights, preserving the scene-depth rejection at each texel.
			const float2 axisWeight = (saturate(1.0 - abs(float2(x, y) - radius)) + saturate(1.0 - abs(float2(x, y) + radius))) * 0.5;
			const float weight = axisWeight.x * axisWeight.y;
#endif
			const float sampleTr = CLOUD_FILTER_TR(int2(x, y));
			transmittanceRange = float2(min(transmittanceRange.x, sampleTr), max(transmittanceRange.y, sampleTr));
			transmittance += sampleTr * weight;
			color += CLOUD_FILTER_LUM(int2(x, y)) * weight;
			weightSum += weight;
		}
	}
	color = weightSum > 0.0 ? color / weightSum : TexCloudResultLum[pixel];
	RWTexFilteredTr[pixel] = weightSum > 0.0 ? clamp(transmittance / weightSum, transmittanceRange.x, transmittanceRange.y) : TexCloudResultTr[pixel];
	RWTexFilteredLum[pixel] = color;
	RWTexFilteredAux[pixel] = metadata;
}

#endif
