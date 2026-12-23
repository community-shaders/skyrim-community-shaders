#include "RTGI/Occlusion.hlsli"

#define CORTAO_FILTER_BENT_NORMAL 1
#define CORTAO_LARGE_FILTER 1
#define CORTAO_FILTER_SYMMETRY 1
#include "RTGI/CORTAO/CORTAOFilterPass.h"

Texture2D<float> PackedTexture : register(t0);
Texture2D<unorm float4> RawOcclusionTexture : register(t1);
RWTexture2D<unorm float4> OcclusionRW : register(u0);

uint4 CortaoGatherPackedData(float2 uv, int2 offset)
{
	return asuint(PackedTexture.GatherRed(RTGI::PointBorderSampler, RTGI::OcclusionUV(uv), offset));
}

// A row for each of the four pixels
float4x4 CortaoGatherSSAO(float2 uv, int2 offset)
{
	uv = RTGI::OcclusionUV(uv);
	return transpose(float4x4(
		RawOcclusionTexture.GatherRed(RTGI::PointBorderSampler, uv, offset),
		RawOcclusionTexture.GatherGreen(RTGI::PointBorderSampler, uv, offset),
		RawOcclusionTexture.GatherBlue(RTGI::PointBorderSampler, uv, offset),
		RawOcclusionTexture.GatherAlpha(RTGI::PointBorderSampler, uv, offset)));
}

void CortaoWriteFilterOutput(int2 pixel, float4 occlusion)
{
	OcclusionRW[pixel] = occlusion;
}

// A thread filters two by two pixels
[numthreads(8, 8, 1)] void main(uint2 quad : SV_DispatchThreadID) {
	CORTAOFilterPassParameters parameters;
	parameters.packedResolution = RTGI::OcclusionResolution();
	parameters.depthSensitivity = RTGI::OCCLUSION_DEPTH_SENSITIVITY;
	parameters.normalSensitivity = RTGI::OCCLUSION_NORMAL_SENSITIVITY;
	parameters._padding0 = 0;
	CortaoFilterPass(quad, parameters);
}
