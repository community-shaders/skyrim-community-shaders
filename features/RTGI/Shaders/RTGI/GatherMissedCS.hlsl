#include "RTGI/Resources.hlsli"
#include "RTGI/Screen.hlsli"

ORG_HEADER_SRV(StructuredBuffer<uint>, MissedPixels, 0)
ORG_HEADER_SRV(StructuredBuffer<uint>, MissedArguments, 1)
ORG_HEADER_UAV(RWTexture2D<float3>, IrradianceRW, 0)

// The pixels that no sample of the blocks around them fits
[numthreads(64, 1, 1)] void main(uint index : SV_DispatchThreadID) {
	if (index >= MissedArguments[3])
		return;
	uint2 pixel = uint2(MissedPixels[index] & 0xFFFF, MissedPixels[index] >> 16);
	float3 position, normal;
	RTGI::LoadSurface(pixel, position, normal);
	IrradianceRW[pixel] = RTGI::GatherSurface(position, normal);
}
