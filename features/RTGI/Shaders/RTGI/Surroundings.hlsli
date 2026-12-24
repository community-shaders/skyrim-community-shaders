#ifndef __RTGI_SURROUNDINGS_HLSLI__
#define __RTGI_SURROUNDINGS_HLSLI__

// What lies around the camera as its probes see it, for what no probe is asked for: fog, raindrops, and what is
// drawn outside the world
namespace RTGI
{
	// Light but for the sky's, in the scene's own encoding, and in w the share of the sky in sight
	ORG_HEADER_SRV(TextureCube<float4>, SurroundingsTexture, 31)

	static const float SURROUNDINGS_LAST_MIP = 5.0;

	// blur from 0 to 1, where all of it is one colour
	float4 SampleSurroundings(SamplerState linearSampler, float3 direction, float blur)
	{
		return SurroundingsTexture.SampleLevel(linearSampler, direction, saturate(blur) * SURROUNDINGS_LAST_MIP);
	}
}

#endif  // __RTGI_SURROUNDINGS_HLSLI__
