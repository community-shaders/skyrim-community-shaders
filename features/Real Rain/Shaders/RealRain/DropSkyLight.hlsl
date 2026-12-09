// Drop sky table: a sub-pixel drop's light for every view direction (Raindrop::DropSkyLightDirect), drawn once a frame
// into a small grid that the rain shells and curtains read in one lookup instead of a dozen sky samples per pixel.
// Drawn with the rain's sky resources bound (RealRain::BindRainResources).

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

#ifdef PSHADER
SamplerState SampSourceTexture : register(s0);

#	define LinearSampler SampSourceTexture
#	define SampColorSampler SampSourceTexture
#	if defined(PHYSICAL_SKY)
#		include "PhysicalSky/Common.hlsli"
#	endif
#	include "RealRain/DropLight.hlsli"

float4 main(float4 position : SV_POSITION) : SV_Target
{
	const float3 direction = Raindrop::SkyTableDirection(position.xy / float2(Raindrop::SkyTableSize));
	return float4(Raindrop::DropSkyLightDirect(direction, SampSourceTexture), 1.0);
}
#endif
