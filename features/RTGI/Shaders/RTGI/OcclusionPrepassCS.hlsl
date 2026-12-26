#include "RTGI/Occlusion.hlsli"

#include "RTGI/CORTAO/CORTAOPrepass.h"

RWTexture2D<uint> PackedRW[8] : register(u0);  // One per mip

float CortaoLoadDepth(int2 pixel)
{
	return RTGI::SceneDepthTexture[pixel];
}

float3 CortaoLoadNormal(int2 pixel)
{
	return RTGI::OcclusionNormal(pixel);
}

void CortaoWritePackedData(int2 pixel, int mip, uint data)
{
	PackedRW[mip][pixel] = data;
}

[numthreads(8, 8, 1)] void main(uint2 pixel : SV_DispatchThreadID) {
	CORTAOPrepassParameters parameters = (CORTAOPrepassParameters)0;
	parameters.packedResolution = RTGI::OcclusionResolution();
	parameters.depthScale = -SharedData::CameraData.z / SharedData::CameraData.w;
	parameters.depthOffset = SharedData::CameraData.x / SharedData::CameraData.w;
	parameters.randomSeed = RTGI::OcclusionSeed();
	parameters.mipCount = clamp(firstbithigh(uint(SharedData::BufferDim.y) / 64) + 1, 1, 8);  // Down to about 64 pixels
	CortaoPrepass(pixel, parameters);
}
