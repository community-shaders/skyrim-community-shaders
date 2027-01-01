#include "Common/ColorManagement.hlsli"
#include "Common/GBuffer.hlsli"
#include "Common/PreExposure.hlsli"
#include "Common/SharedData.hlsli"

#if defined(RAYTRACED_GI)
#	include "RTGI/WaterReflections.hlsli"
#	define LinearSampler RTGI::LinearClampSampler
#else
SamplerState LinearSampler : register(s0);
#endif

// The last part of the deferred composite of water: Water.hlsl has drawn it into MainRW without its reflection

Texture2D<float4> WaterReflectionTexture : register(t11);  // The second output of Water.hlsl. z is 0 without water
TextureCube<float4> CubeMapTex : register(t13);            // The game's sky and distant land
RWTexture2D<float4> MainRW : register(u0);

[numthreads(8, 8, 1)] void main(uint2 pixel : SV_DispatchThreadID) {
	float4 reflection = WaterReflectionTexture[pixel];
	if (reflection.z <= 0.0)
		return;
	// Read for each pixel, unfiltered, so that the sky stays sharp
	float3 direction = GBuffer::DecodeNormal(reflection.xy), light = 0.0;
	[branch] if (reflection.w > 0.0)
		light = CubeMapTex.SampleLevel(LinearSampler, direction, 0.0).rgb;
#if defined(RAYTRACED_GI)
	light = reflection.w > 0.0 ? ColorManagement::SceneToLinear(light) : RTGI::FarReflectedLight(direction);
	light = ColorManagement::LinearToScene(RTGI::ReflectedByWater(pixel, direction, light));
#endif
	float4 water = MainRW[pixel];
	MainRW[pixel] = float4(water.rgb + PreExposure::Encode(light) * reflection.z, water.a);
}
