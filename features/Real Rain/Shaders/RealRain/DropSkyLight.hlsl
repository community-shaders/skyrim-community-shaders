// Drop sky table: a sub-pixel drop's light for every view direction (Raindrop::DropSkyLightDirect), written once a frame
// into a small grid that the rain shells and curtains read in one lookup instead of a dozen sky samples per pixel.

#include "RealRain/RainOrg.hlsli"
#define RAIN_SKY_TABLE_RESOURCES(X)                \
	X(SHARED, ConstantBuffer, Shared, 0)           \
	X(SAMPLER, SamplerState, SampSourceTexture, 0) \
	X(LATCH, RainSkyTable, RainSky, 0)             \
	X(LATCH, RainPassValues, RainPass, 1)          \
	X(UAV, RWTexture2D<float4>, SkyTableRW, 0)
ORG_PUSH_BLOCK(RAIN_SKY_TABLE_RESOURCES(ORG_HANDLE))
RAIN_ORG_HEADER_RESOURCES

#include "Common/ColorManagement.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "Common/Math.hlsli"
#include "Common/SharedData.hlsli"
#include "RealRain/Raindrop.hlsli"

ORG_RESOURCE(SAMPLER, SamplerState, SampSourceTexture, 0)

#define LinearSampler SampSourceTexture
#define SampColorSampler SampSourceTexture
#if defined(PHYSICAL_SKY)
#	include "Common/PhysicalSky/Common.hlsli"
#endif
#include "RealRain/DropLight.hlsli"

float4 SkyTableEntry(float2 position)
{
	const float3 direction = Raindrop::SkyTableDirection(position / float2(Raindrop::SkyTableSize));
	return float4(Raindrop::DropSkyLightDirect(direction, SampSourceTexture), 1.0);
}

ORG_RESOURCE(UAV, RWTexture2D<float4>, SkyTableRW, 0)

[numthreads(8, 8, 1)] void main(uint2 texel : SV_DispatchThreadID) {
	SkyTableRW[texel] = SkyTableEntry(float2(texel) + 0.5);
}
