#ifndef __RTGI_SCREEN_HLSLI__
#define __RTGI_SCREEN_HLSLI__

#include "Common/FrameBuffer.hlsli"
#include "Common/GBuffer.hlsli"
#include "Common/SharedData.hlsli"
#include "RTGI/Gather.hlsli"

namespace RTGI
{
	Texture2D<float3> MasksTexture : register(t10);  // y is LightFromBehind, except where x is above 0, which is skin
	Texture2D<float> SceneDepthTexture : register(t12);
	Texture2D<unorm float3> NormalRoughnessTexture : register(t13);

	// Position relative to the camera
	float3 ScreenPosition(uint2 pixel, float depth)
	{
		float2 uv = (float2(pixel) + 0.5) * SharedData::BufferDim.zw * FrameBuffer::DynamicResolutionParams2.xy;
		float4 position = mul(FrameBuffer::CameraViewProjInverse, float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, depth, 1.0));
		return position.xyz / position.w;
	}

	// Position relative to the camera and world normal. False for the sky
	bool LoadSurface(uint2 pixel, out float3 position, out float3 normal)
	{
		float depth = SceneDepthTexture[pixel];
		position = ScreenPosition(pixel, depth);
		normal = normalize(mul(FrameBuffer::CameraViewInverse, float4(GBuffer::DecodeNormal(NormalRoughnessTexture[pixel].xy), 0.0)).xyz);
		return depth < 1.0;
	}

	// Share of the light that a leaf gets through its back. 0 for all else
	float LightFromBehind(uint2 pixel)
	{
		float3 masks = MasksTexture[pixel];
		return masks.x > 0.0 ? 0.0 : masks.y;
	}

	// Light at one pixel of a block for any normal: the square root of the irradiance is root + the sum of normal[i] *
	// slope[i]. Mirrors RTGI::CreateResources
	struct BlockSample
	{
		float3 root;
		uint normal;
		float3 position;  // Relative to the camera. 0 for none
		float3 slope[3];
	};
}

#endif  // __RTGI_SCREEN_HLSLI__
