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
	Texture2D<unorm float4> OcclusionTexture : register(t17);  // Bent normal, and ambient visibility in w

	static const float FAR_AWAY = 1e9;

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

	// Normal of the geometry at a pixel, without the normal map, from the depth of its neighbours. On each axis the nearer one
	// is more likely to belong to the same surface. Past the edge of the screen there is none. flat: both do, so that the result is certain
	float3 FaceNormal(uint2 pixel, float3 position, out bool flat)
	{
		static const float TOLERANCE = 1.0, TOLERANCE_SHARE = 0.002;  // Units, share of the distance
		uint2 before = max(pixel, 1) - 1, after = min(pixel + 1, Dimensions - 1);
		float3 right = after.x == pixel.x ? FAR_AWAY : ScreenPosition(uint2(after.x, pixel.y), SceneDepthTexture[uint2(after.x, pixel.y)]) - position;
		float3 left = before.x == pixel.x ? FAR_AWAY : position - ScreenPosition(uint2(before.x, pixel.y), SceneDepthTexture[uint2(before.x, pixel.y)]);
		float3 down = after.y == pixel.y ? FAR_AWAY : ScreenPosition(uint2(pixel.x, after.y), SceneDepthTexture[uint2(pixel.x, after.y)]) - position;
		float3 up = before.y == pixel.y ? FAR_AWAY : position - ScreenPosition(uint2(pixel.x, before.y), SceneDepthTexture[uint2(pixel.x, before.y)]);
		float3 normal = normalize(cross(dot(right, right) < dot(left, left) ? right : left, dot(down, down) < dot(up, up) ? down : up));
		flat = max(abs(dot(right - left, normal)), abs(dot(down - up, normal))) < TOLERANCE + TOLERANCE_SHARE * length(position);
		return dot(normal, position) > 0.0 ? -normal : normal;
	}

	// The normal that the occlusion pass uses, see OcclusionNormal
	float3 OcclusionFace(uint2 pixel, float3 position)
	{
		int2 last = int2(Dimensions) - 1;
		float depth = SceneDepthTexture[pixel];
		float3 steps[2];
		[unroll] for (uint i = 0; i < 2; i++)
		{
			int2 along = int2(1 - i, i), before = max(int2(pixel) - along, 0), after = min(int2(pixel) + along, last);
			float d0 = SceneDepthTexture[before], d1 = SceneDepthTexture[after];
			bool continues = ContinuesBefore(SceneDepthTexture[max(int2(pixel) - 2 * along, 0)], d0, depth, d1, SceneDepthTexture[min(int2(pixel) + 2 * along, last)]);
			bool first = all(after == int2(pixel)) || (continues && all(before != int2(pixel) || along == 0));
			steps[i] = first ? position - ScreenPosition(before, d0) : ScreenPosition(after, d1) - position;
		}
		float3 normal = normalize(cross(steps[0], steps[1]));
		return dot(normal, position) > 0.0 ? -normal : normal;
	}

	// Just beyond the near plane is only the first person model. The game squeezes its depth, so that its shape is lost
	bool IsFirstPerson(uint2 pixel)
	{
		static const float FIRST_PERSON_DEPTH = 18.0;  // Units
		return SharedData::GetScreenDepth(SceneDepthTexture[pixel]) < FIRST_PERSON_DEPTH;
	}

	// The normal for ambient light, turned to what nearby occluders leave open: a cone around the bent normal [Jimenez et al. 2016]. Light that
	// changes linearly with the direction has the same mean over that cone as over the hemisphere around a longer normal, as a cone is more one-sided.
	// The result is applied to the square root of the light, so it is longer by the root. The turn is relative to the normal that the
	// occlusion pass uses
	float3 OpenNormal(uint2 pixel, float3 position, float3 normal)
	{
		static const float LEAST = 0.2;  // Occlusion with the full effect. Below it the bent normal mostly shows the smoothed faces of the mesh
		float4 occlusion = OcclusionTexture[pixel];
		[branch] if (occlusion.w < 1.0 && LightFromBehind(pixel) == 0.0)
		{
			float3 open = normalize(occlusion.xyz * 2.0 - 1.0), face = OcclusionFace(pixel, position);
			float edge = sqrt(1.0 - occlusion.w);  // Cosine of the angle between the axis and the edge of the cone
			float longer = sqrt((1.0 + edge + edge * edge) / (1.0 + edge));
			normal += dot(open, face) > 0.0 ? (longer * open - face) * saturate((1.0 - occlusion.w) / LEAST) : 0.0;
		}
		return normal;
	}
}

#endif  // __RTGI_SCREEN_HLSLI__
