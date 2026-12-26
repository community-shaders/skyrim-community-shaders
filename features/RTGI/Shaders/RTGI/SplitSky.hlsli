#ifndef __RTGI_SPLIT_SKY_HLSLI__
#define __RTGI_SPLIT_SKY_HLSLI__

#include "Common/SharedData.hlsli"
#include "RTGI/Common.hlsli"

namespace RTGI
{
	// What an unpacked ray adds to the reflection atlases: its radiance, or for a ray that reached the sky 1 in w.
	// Reflections take the sky's own light from its cube map
	float4 SplitSky(float4 ray)
	{
		bool sky = Missed(ray.w) && !(SharedData::InInterior || SharedData::HideSky);
		return sky ? float4(0.0, 0.0, 0.0, 1.0) : float4(ray.rgb, 0.0);
	}
}

#endif  // __RTGI_SPLIT_SKY_HLSLI__
