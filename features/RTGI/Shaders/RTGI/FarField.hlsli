#ifndef __RTGI_FAR_FIELD_HLSLI__
#define __RTGI_FAR_FIELD_HLSLI__

// A cube map of the light around the camera, for draws that do not sample the probes: fog, raindrops, and anything outside
// the world
namespace RTGI
{
	// Light without the sky's, in the scene's encoding, and in w the sky's visibility
	TextureCube<float4> FarFieldTexture : register(t31);

	// Index of the last mip of this and of FilteredSky: kCubeMips in RTGI.h - 1
	static const float LAST_CUBE_MIP = 5.0;
}

#endif  // __RTGI_FAR_FIELD_HLSLI__
