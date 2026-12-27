#ifndef __RTGI_LIGHT_OCCLUSION_HLSLI__
#define __RTGI_LIGHT_OCCLUSION_HLSLI__

#include "Common/SharedData.hlsli"

// Occlusion of direct lights, derived from the ambient occlusion
namespace RTGI
{
	Texture2D<unorm float4> OcclusionTexture : register(t58);  // Bent normal and visibility

	// The occluders as a horizon around the surface, higher on the side opposite to the bent normal
	struct LightOcclusion
	{
		float3 normal;
		float3 lean;   // Tangential part of the bent normal, up to 1 where only one side is blocked
		float height;  // Sine of the mean horizon angle, 0 without occlusion
	};

	LightOcclusion NoLightOcclusion()
	{
		return (LightOcclusion)0;
	}

	// The occlusion pass uses face normals, so the lean is relative to the face normal, not the shading normal. Surfaces
	// missing from the depth prepass get no occlusion, as the texture then holds that of the surface behind. position is
	// relative to the camera
	LightOcclusion LoadLightOcclusion(float3 screenPosition, float3 position, float3 normal)
	{
		static const float SAME_DISTANCE = 0.01;            // Relative
		static const float DEPTH_ROUNDING = 2.0 / 65535.0;  // The depth texture may have 16 bits only
		// Derivatives must come before any return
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
		// For a horizon sine of h (1 - k cos a), with a the azimuth from the direction of the lean, the tangent of the
		// bent normal's tilt is about 3/2 h^2 k
		float blocked = 1.0 - occlusion.w;
		result.lean = (open / along - face) / (1.5 * blocked);
		result.lean /= max(length(result.lean), 1.0);
		result.height = sqrt(blocked / (1.0 + 0.5 * dot(result.lean, result.lean)));
		return result;
	}

	// The horizon is approximate, so a light fades out below it instead of being cut off. The open side keeps the mean
	// height, as corners look flat otherwise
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
