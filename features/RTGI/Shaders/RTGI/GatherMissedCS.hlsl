#include "RTGI/Screen.hlsli"

StructuredBuffer<uint> MissedPixels : register(t0);
Buffer<uint> MissedArguments : register(t1);
RWTexture2D<float3> IrradianceRW : register(u0);

// Gathers at full resolution for the pixels UpscaleCS found no sample for
[numthreads(64, 1, 1)] void main(uint index : SV_DispatchThreadID) {
	if (index >= MissedArguments[3])
		return;
	uint2 pixel = uint2(MissedPixels[index] & 0xFFFF, MissedPixels[index] >> 16);
	float3 position, normal;
	RTGI::LoadSurface(pixel, position, normal);
	IrradianceRW[pixel] = RTGI::GatherSurface(position, normal);
}
