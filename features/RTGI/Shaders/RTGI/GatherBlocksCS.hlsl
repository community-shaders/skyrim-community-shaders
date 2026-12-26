#include "RTGI/Screen.hlsli"

StructuredBuffer<uint> BlockPixels : register(t0);
RWStructuredBuffer<float4> BlockSamplesRW : register(u0);  // Two per sample: irradiance and validity, then position and normal

[numthreads(64, 1, 1)] void main(uint index : SV_DispatchThreadID) {
	uint2 dimensions = RTGI::Dimensions;
	if (index >= RTGI::BlocksX * ((dimensions.y + RTGI::BLOCK - 1) / RTGI::BLOCK) * 2)
		return;
	uint picked = BlockPixels[index];
	float4 irradiance = 0.0, geometry = 0.0;
	if (picked != 0) {
		float3 position, normal;
		RTGI::LoadSurface(uint2((picked - 1) % dimensions.x, (picked - 1) / dimensions.x), position, normal);
		irradiance = float4(RTGI::GatherSurface(position, normal), 1.0);
		geometry = float4(position, asfloat(RTGI::PackDirection(normal)));
	}
	BlockSamplesRW[index * 2] = irradiance;
	BlockSamplesRW[index * 2 + 1] = geometry;
}
