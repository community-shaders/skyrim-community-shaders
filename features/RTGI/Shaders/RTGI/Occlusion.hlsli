#ifndef __RTGI_OCCLUSION_HLSLI__
#define __RTGI_OCCLUSION_HLSLI__

#include "Common/FrameBuffer.hlsli"
#include "Common/SharedData.hlsli"
#include "RTGI/Common.hlsli"

// Ambient occlusion and bent normals (CORTAO, circular occluder ray traced ambient occlusion) below the probe spacing. The
// deferred composite applies them to ambient light and reflections, and LightOcclusion.hlsli to direct lights. It runs
// before lighting, so it only has the depth prepass. The files in CORTAO are Carbon Engine's, unchanged apart from include
// paths. Its view space looks down -z
namespace RTGI
{
	static const float OCCLUSION_RADIUS = 1.0;  // Relative to the screen's height. Limits the reach where the camera is close
	static const float OCCLUSION_MIP_BIAS = -4.0;
	static const float OCCLUSION_MAX_SLOPE = 4.0;
	static const float OCCLUSION_BACKFACE_THRESHOLD = 0.5;
	static const float OCCLUSION_BACKFACE_BOOST = 3.0;
	static const float OCCLUSION_DEPTH_SENSITIVITY = 512.0;
	static const float OCCLUSION_NORMAL_SENSITIVITY = 16.0;

	Texture2D<float> SceneDepthTexture : register(t12);
	SamplerState PointBorderSampler : register(s1);

	uint OcclusionResolution()
	{
		return Dimensions.x | (Dimensions.y << 16);
	}

	// Constant without temporal anti-aliasing
	uint OcclusionSeed()
	{
		return Hash(SharedData::FrameCount);
	}

	// View space position, looking down -z
	float3 OcclusionPosition(int2 pixel, float depth)
	{
		float2 clip = (float2(pixel) + 0.5) / float2(Dimensions) * float2(2.0, -2.0) + float2(-1.0, 1.0);
		return float3(clip / float2(FrameBuffer::CameraProj[0][0], FrameBuffer::CameraProj[1][1]), -1.0) * SharedData::GetScreenDepth(depth);
	}

	// Derivative of the position along a screen axis, from the side whose two pixels best extrapolate to this pixel's
	// depth, so that it does not cross depth edges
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

	// Distance up to which occluders count, in units: the spacing of the probes around the surface, between which smaller things are lost
	float OcclusionReach(int2 pixel, float depth)
	{
		float3 position = mul((float3x3)FrameBuffer::CameraViewInverse, OcclusionPosition(pixel, depth) * float3(1.0, 1.0, -1.0));
		GridPair grids = FindGrids(position + FrameBuffer::CameraPosAdjust.xyz);
		return GridSpacing(grids.first) * (1.0 + grids.share);  // The next grid has twice the spacing
	}

	float3 OcclusionNormal(int2 pixel)
	{
		float depth = SceneDepthTexture[pixel];
		float3 normal = cross(OcclusionStep(pixel, depth, int2(0, 1)), OcclusionStep(pixel, depth, int2(1, 0)));
		normal *= rsqrt(max(dot(normal, normal), 1e-20));
		return dot(normal, OcclusionPosition(pixel, depth)) > 0.0 ? -normal : normal;
	}

	// Dynamic resolution: from the rendered area to texture coordinates
	float2 OcclusionUV(float2 uv)
	{
		return uv * float2(Dimensions) * SharedData::BufferDim.zw;
	}
}

#endif  // __RTGI_OCCLUSION_HLSLI__
