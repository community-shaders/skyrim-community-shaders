#ifndef __RTGI_FAR_FIELD_HLSLI__
#define __RTGI_FAR_FIELD_HLSLI__

// A cube map of the light around the camera, for draws that do not sample the probes: fog, raindrops, and anything outside
// the world
namespace RTGI
{
	// Light without the sky's, in the scene's encoding, and in w the sky's visibility
	TextureCube<float4> FarFieldTexture : register(t31);

	// Of this and of FilteredSky. Mirrors kCubeMips in RTGI.h
	static const float LAST_CUBE_MIP = 5.0;

	// blur: 0 is sharp, 1 the mean of all directions
	float4 SampleFarField(SamplerState linearSampler, float3 direction, float blur)
	{
		return FarFieldTexture.SampleLevel(linearSampler, direction, saturate(blur) * LAST_CUBE_MIP);
	}
}

#endif  // __RTGI_FAR_FIELD_HLSLI__
