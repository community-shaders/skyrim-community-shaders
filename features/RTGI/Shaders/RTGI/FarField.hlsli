#ifndef __RTGI_FAR_FIELD_HLSLI__
#define __RTGI_FAR_FIELD_HLSLI__

#include "Common/ColorManagement.hlsli"
#include "RTGI/Common.hlsli"

// A cube map of the light around the camera, for draws that do not sample the probes: fog, raindrops, and anything outside
// the world. It also stands in for probes that have just come into view and have no light yet
namespace RTGI
{
	// Light without the sky's, in the scene's encoding, and in w the sky's visibility
	TextureCube<float4> FarFieldTexture : register(t31);

	// Index of the last mip of this and of FilteredSky: kCubeMips in RTGI.h - 1
	static const float LAST_CUBE_MIP = 5.0;

#if defined(RTGI_FORWARD)
	TextureCube<float4> FilteredSky : register(t56);  // Mips are evenly spaced in roughness. w: intensity setting
#else
	TextureCube<float4> FilteredSky : register(t19);
#endif

	// Linear light around the camera without the sky's, and in w the visibility of the sky
	float4 LightAround(float3 direction, float roughness)
	{
		float4 around = FarFieldTexture.SampleLevel(LinearClampSampler, direction, roughness * LAST_CUBE_MIP);
		return float4(ColorManagement::SceneToLinear(around.rgb), around.w);
	}

	// The same with the sky, without the reflected sky setting
	float3 SurroundingLight(float3 direction, float roughness)
	{
		float4 around = LightAround(direction, roughness);
		return around.rgb + around.w * FilteredSky.SampleLevel(LinearClampSampler, direction, roughness * LAST_CUBE_MIP).rgb;
	}
}

#endif  // __RTGI_FAR_FIELD_HLSLI__
