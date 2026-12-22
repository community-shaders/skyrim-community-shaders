// Drop sky table: a sub-pixel drop's light for every view direction (Raindrop::DropSkyLightDirect), drawn once a frame
// into a small grid that the rain shells and curtains read in one lookup instead of a dozen sky samples per pixel.
// Drawn with the rain's sky resources bound (RealRain::BindRainResources). The render graph dispatches it instead (CSHADER).

#include "RealRain/RainOrg.hlsli"
#define RAIN_SKY_TABLE_RESOURCES(X)                \
	X(SHARED, ConstantBuffer, Shared, 0)           \
	X(SAMPLER, SamplerState, SampSourceTexture, 0) \
	X(LATCH, RainSkyTable, RainSky, 0)             \
	X(LATCH, RainPassValues, RainPass, 1)          \
	X(UAV, RWTexture2D<float4>, SkyTableRW, 0)
#if defined(RAIN_ORG)
ORG_PUSH_BLOCK(RAIN_SKY_TABLE_RESOURCES(ORG_HANDLE))
RAIN_ORG_HEADER_RESOURCES
#endif

#include "Common/ColorManagement.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "Common/Math.hlsli"
#include "Common/SharedData.hlsli"
#include "RealRain/Raindrop.hlsli"

#ifdef VSHADER
float4 main(uint vertexID : SV_VertexID) : SV_POSITION
{
	const float2 corner = float2((vertexID << 1) & 2, vertexID & 2);
	return float4(corner * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
}
#endif

#if defined(PSHADER) || defined(CSHADER)
ORG_RESOURCE(SAMPLER, SamplerState, SampSourceTexture, 0)

#	define LinearSampler SampSourceTexture
#	define SampColorSampler SampSourceTexture
#	if defined(PHYSICAL_SKY)
#		include "PhysicalSky/Common.hlsli"
#	endif
#	include "RealRain/DropLight.hlsli"

float4 SkyTableEntry(float2 position)
{
	const float3 direction = Raindrop::SkyTableDirection(position / float2(Raindrop::SkyTableSize));
	return float4(Raindrop::DropSkyLightDirect(direction, SampSourceTexture), 1.0);
}

#	ifdef CSHADER
ORG_RESOURCE(UAV, RWTexture2D<float4>, SkyTableRW, 0)

[numthreads(8, 8, 1)] void main(uint2 texel : SV_DispatchThreadID) {
	SkyTableRW[texel] = SkyTableEntry(float2(texel) + 0.5);
}
#	else
float4 main(float4 position : SV_POSITION) : SV_Target
{
	return SkyTableEntry(position.xy);
}
#	endif
#endif
