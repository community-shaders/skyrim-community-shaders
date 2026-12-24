#ifndef __RTGI_SCREEN_HLSLI__
#define __RTGI_SCREEN_HLSLI__

#include "Common/FrameBuffer.hlsli"
#include "Common/GBuffer.hlsli"
#include "Common/SharedData.hlsli"
#include "RTGI/Gather.hlsli"

namespace RTGI
{
	ORG_HEADER_SRV(Texture2D<float>, SceneDepthTexture, 12)
	ORG_HEADER_SRV(Texture2D<unorm float3>, NormalRoughnessTexture, 13)

	// From the camera
	float3 ScreenPosition(uint2 pixel, float depth)
	{
		float2 uv = (float2(pixel) + 0.5) * SharedData::BufferDim.zw * FrameBuffer::DynamicResolutionParams2.xy;
		float4 position = mul(FrameBuffer::CameraViewProjInverse, float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, depth, 1.0));
		return position.xyz / position.w;
	}

	// False for the sky
	bool LoadSurface(uint2 pixel, out float3 position, out float3 normal)
	{
		float depth = SceneDepthTexture[pixel];
		position = ScreenPosition(pixel, depth);
		normal = normalize(mul(FrameBuffer::CameraViewInverse, float4(GBuffer::DecodeNormal(NormalRoughnessTexture[pixel].xy), 0.0)).xyz);
		return depth < 1.0;
	}

	float3 GatherSurface(float3 position, float3 normal)
	{
		return GatherIrradiance(position + FrameBuffer::CameraPosAdjust.xyz, normal, -normalize(position));
	}
}

#endif  // __RTGI_SCREEN_HLSLI__
