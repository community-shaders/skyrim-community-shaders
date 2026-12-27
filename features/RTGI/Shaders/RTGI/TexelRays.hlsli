#ifndef __RTGI_TEXEL_RAYS_HLSLI__
#define __RTGI_TEXEL_RAYS_HLSLI__

#include "RTGI/Common.hlsli"

// The rays that reach each texel of a probe's radiance map, and their weights. Probes in the same cycle share their ray
// directions and the rotations repeat, so one table serves all probes
namespace RTGI
{
	static const float LEAST_WEIGHT = 1e-3;  // Rays below this are ignored
	static const uint RADIANCE_MAP = RADIANCE_TEXELS * RADIANCE_TEXELS;
	static const uint TEXEL_RAYS = 6;  // The most that reach one texel in any of the rotations

	// Two entries per component, each with the ray in the low byte and the square root of its weight in the high one.
	// Unused entries are 0
	typedef uint3 TexelRays;

	uint TexelRaysPlace(uint cycle, uint texel)
	{
		return cycle % ROTATIONS * RADIANCE_MAP + texel;
	}

	uint PackTexelRay(uint ray, float weight)
	{
		return ray | uint(sqrt(weight) * 255.0 + 0.5) << 8;
	}

	uint TexelRay(TexelRays packed, uint i)
	{
		return packed[i / 2] >> (i % 2 * 16) & 0xFFFF;
	}

	float TexelRayWeight(uint entry)
	{
		float root = float(entry >> 8) / 255.0;
		return root * root;
	}

	// The direction of a texel of the radiance map
	float3 TexelDirection(uint texel)
	{
		return OctDecode((float2(texel % RADIANCE_TEXELS, texel / RADIANCE_TEXELS) + 0.5) / float(RADIANCE_TEXELS) * 2.0 - 1.0);
	}
}

#endif  // __RTGI_TEXEL_RAYS_HLSLI__
