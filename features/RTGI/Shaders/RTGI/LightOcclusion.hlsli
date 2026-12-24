#ifndef __RTGI_LIGHT_OCCLUSION_HLSLI__
#define __RTGI_LIGHT_OCCLUSION_HLSLI__

#include "Common/SharedData.hlsli"

// How much of a light the ambient occlusion lets through, for lights with and without shadows of their own
namespace RTGI
{
	ORG_HEADER_SRV(Texture2D<unorm float4>, OcclusionTexture, 58)  // The way light can come in, and how much of it does

	// What blocks the light rises all around a surface up to a height, more on the side that the light leans away from
	struct LightOcclusion
	{
		float3 normal;
		float3 lean;   // Along the surface, up to 1 where only one side is blocked
		float height;  // The sine of the mean angle over the surface, none for no occlusion
	};

	LightOcclusion NoLightOcclusion()
	{
		return (LightOcclusion)0;
	}

	// The occlusion knows the bare triangles alone, so its lean is from their normal and not from the smooth one. A
	// surface the depth prepass has not drawn has no occlusion: the texture holds that of what lies behind it. The
	// position is from the camera
	LightOcclusion LoadLightOcclusion(float3 screenPosition, float3 position, float3 normal)
	{
		static const float SAME_DISTANCE = 0.01;            // Of the distance
		static const float DEPTH_ROUNDING = 2.0 / 65535.0;  // The depth texture may have 16 bits only
		// Before anything returns: a pixel whose neighbours have left the function has no derivatives
		float3 face = normalize(cross(ddx(position), ddy(position)));
		uint2 pixel = uint2(screenPosition.xy);
		float4 occlusion = OcclusionTexture[pixel];
		float depth = SharedData::DepthTexture[pixel].x;
		float distance = SharedData::GetScreenDepth(screenPosition.z);
		bool same = abs(depth - screenPosition.z) <= DEPTH_ROUNDING || abs(SharedData::GetScreenDepth(depth) - distance) <= SAME_DISTANCE * distance;
		float3 open = normalize(occlusion.xyz * 2.0 - 1.0);
		face = dot(face, position) > 0.0 ? -face : face;
		float along = dot(open, face);
		if (occlusion.w >= 1.0 || !same || along <= 0.0)
			return NoLightOcclusion();
		LightOcclusion result;
		result.normal = normal;
		// Blocked up to a sine of h (1 - k cos), the light leans by a tangent of 3/2 h^2 k. A lean that the blocked share
		// cannot explain is no lean: on an edge a pixel or two wide the occlusion takes the normal of the face beside it
		static const float BELIEVED = 1.5, DISMISSED = 3.0;
		float blocked = 1.0 - occlusion.w;
		result.lean = (open / along - face) / (1.5 * blocked);
		float leaning = length(result.lean);
		result.lean /= max(leaning, 1.0);
		result.height = sqrt(blocked / (1.0 + 0.5 * dot(result.lean, result.lean))) * (1.0 - smoothstep(BELIEVED, DISMISSED, leaning));
		return result;
	}

	// The occlusion's shape is rough, so a light fades as it sinks below the height. The open side keeps the mean height:
	// corners look flat without
	float LightVisibility(LightOcclusion occlusion, float3 lightDirection)
	{
		static const float FADE = 0.5;
		if (occlusion.height <= 0.0)
			return 1.0;
		float up = dot(occlusion.normal, lightDirection);
		float side = saturate(-dot(occlusion.lean, lightDirection) * rsqrt(max(1.0 - up * up, 1e-4)));
		float height = occlusion.height * (1.0 + side);
		return smoothstep(height - FADE, height, up);
	}
}

#endif  // __RTGI_LIGHT_OCCLUSION_HLSLI__
