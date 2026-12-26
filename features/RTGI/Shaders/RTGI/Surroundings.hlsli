#ifndef __RTGI_SURROUNDINGS_HLSLI__
#define __RTGI_SURROUNDINGS_HLSLI__

// A cube map of the light around the camera, for draws that do not sample the probes: fog, raindrops, and anything outside
// the world
namespace RTGI
{
	// Light without the sky's, in the scene's encoding, and in w the sky's visibility
	TextureCube<float4> SurroundingsTexture : register(t31);

	static const float SURROUNDINGS_LAST_MIP = 5.0;

	// blur: 0 is sharp, 1 the mean of all directions
	float4 SampleSurroundings(SamplerState linearSampler, float3 direction, float blur)
	{
		return SurroundingsTexture.SampleLevel(linearSampler, direction, saturate(blur) * SURROUNDINGS_LAST_MIP);
	}
}

#endif  // __RTGI_SURROUNDINGS_HLSLI__
