#ifndef __RTGI_LIGHT_OCCLUSION_HLSLI__
#define __RTGI_LIGHT_OCCLUSION_HLSLI__

#include "Common/SharedData.hlsli"

// How much of a light the ambient occlusion lets through, for lights with and without shadows of their own
namespace RTGI
{
	Texture2D<unorm float4> OcclusionTexture : register(t58);  // The way light can come in, and how much of it does

	struct LightOcclusion
	{
		float3 open;   // The middle of the cone that light can come in by
		float cosine;  // Its edge
	};

	LightOcclusion NoLightOcclusion()
	{
		LightOcclusion result;
		result.open = 0.0;
		result.cosine = -1.0;
		return result;
	}

	// The occlusion knows the bare triangles alone: how far it leans away from their normal is what counts, from the
	// surface's own smooth one. A surface the depth prepass has not drawn has no occlusion: the texture holds that of
	// what lies behind it. The position is from the camera
	LightOcclusion LoadLightOcclusion(float3 screenPosition, float3 position, float3 normal)
	{
		static const float SAME_DISTANCE = 0.01;            // Of the distance
		static const float DEPTH_ROUNDING = 2.0 / 65535.0;  // The depth texture may have 16 bits only
		uint2 pixel = uint2(screenPosition.xy);
		float4 occlusion = OcclusionTexture[pixel];
		float depth = SharedData::DepthTexture[pixel].x;
		float distance = SharedData::GetScreenDepth(screenPosition.z);
		bool same = abs(depth - screenPosition.z) <= DEPTH_ROUNDING || abs(SharedData::GetScreenDepth(depth) - distance) <= SAME_DISTANCE * distance;
		if (occlusion.w >= 1.0 || !same)
			return NoLightOcclusion();
		float3 face = normalize(cross(ddx(position), ddy(position)));
		face = dot(face, position) > 0.0 ? -face : face;
		LightOcclusion result;
		result.open = normalize(normal + normalize(occlusion.xyz * 2.0 - 1.0) - face);
		// The cone that holds the open share of a hemisphere's cosine weighted light
		result.cosine = sqrt(saturate(1.0 - occlusion.w));
		return result;
	}

	// A light inside the cone is untouched. Outside it fades, as the cone is only the rough shape of the opening
	float LightVisibility(LightOcclusion occlusion, float3 lightDirection)
	{
		static const float FADE = 0.5;
		return occlusion.cosine < 0.0 ? 1.0 : smoothstep(occlusion.cosine - FADE, occlusion.cosine, dot(occlusion.open, lightDirection));
	}
}

#endif  // __RTGI_LIGHT_OCCLUSION_HLSLI__
