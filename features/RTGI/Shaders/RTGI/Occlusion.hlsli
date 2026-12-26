#ifndef __RTGI_OCCLUSION_HLSLI__
#define __RTGI_OCCLUSION_HLSLI__

#include "Common/FrameBuffer.hlsli"
#include "Common/SharedData.hlsli"
#include "RTGI/Common.hlsli"

// Circular occluder ray traced ambient occlusion, for the contact shadows that are finer than the probes'
// spacing, and the way the light can come in, by which it shadows every light. It has only the depth of the prepass
// to go by, as it is needed before anything is lit. The files in CORTAO are Carbon Engine's, unchanged but for their include paths. Its view space looks down -z
namespace RTGI
{
	static const float OCCLUSION_RADIUS = 0.2;  // Of the screen's height, and at most this far:
	static const float OCCLUSION_REACH = 35.0;  // Half the spacing of the closest probes. They know of what lies beyond, which would count twice
	static const float OCCLUSION_MIP_BIAS = -4.0;
	static const float OCCLUSION_MAX_SLOPE = 4.0;
	static const float OCCLUSION_BACKFACE_THRESHOLD = 0.5;
	static const float OCCLUSION_BACKFACE_BOOST = 0.5;
	static const float OCCLUSION_DEPTH_SENSITIVITY = 512.0;
	static const float OCCLUSION_NORMAL_SENSITIVITY = 16.0;

	Texture2D<float> SceneDepthTexture : register(t12);
	SamplerState PointBorderSampler : register(s1);

	uint OcclusionResolution()
	{
		return Dimensions.x | (Dimensions.y << 16);
	}

	// Stays the same without temporal anti-aliasing
	uint OcclusionSeed()
	{
		return Hash(SharedData::FrameCount);
	}

	// A pixel's place in view space, which looks down -z
	float3 OcclusionPosition(int2 pixel, float depth)
	{
		float2 clip = (float2(pixel) + 0.5) / float2(Dimensions) * float2(2.0, -2.0) + float2(-1.0, 1.0);
		return float3(clip / float2(FrameBuffer::CameraProj[0][0], FrameBuffer::CameraProj[1][1]), -1.0) * SharedData::GetScreenDepth(depth);
	}

	// The step along a surface from one pixel to the next, towards the side that continues it: there the depths of
	// two pixels lie on a line with the middle one
	float3 OcclusionStep(int2 pixel, float depth, int2 along)
	{
		int2 last = int2(Dimensions) - 1;
		int2 before = max(pixel - along, 0), after = min(pixel + along, last);
		float d0 = SceneDepthTexture[before], d1 = SceneDepthTexture[after];
		float error0 = abs(2.0 * d0 - SceneDepthTexture[max(pixel - 2 * along, 0)] - depth);
		float error1 = abs(2.0 * d1 - SceneDepthTexture[min(pixel + 2 * along, last)] - depth);
		float3 position = OcclusionPosition(pixel, depth);
		bool first = all(after == pixel) || (error0 < error1 && all(before != pixel || along == 0));
		return first ? position - OcclusionPosition(before, d0) : OcclusionPosition(after, d1) - position;
	}

	float3 OcclusionNormal(int2 pixel)
	{
		float depth = SceneDepthTexture[pixel];
		float3 normal = cross(OcclusionStep(pixel, depth, int2(0, 1)), OcclusionStep(pixel, depth, int2(1, 0)));
		normal *= rsqrt(max(dot(normal, normal), 1e-20));
		return dot(normal, OcclusionPosition(pixel, depth)) > 0.0 ? -normal : normal;
	}

	// From the rendered part of the screen to the whole texture
	float2 OcclusionUV(float2 uv)
	{
		return uv * float2(Dimensions) * SharedData::BufferDim.zw;
	}
}

#endif  // __RTGI_OCCLUSION_HLSLI__
