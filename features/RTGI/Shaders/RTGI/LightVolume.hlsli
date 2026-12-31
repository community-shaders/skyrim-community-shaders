#ifndef __RTGI_LIGHT_VOLUME_HLSLI__
#define __RTGI_LIGHT_VOLUME_HLSLI__

// Light in the air, for shaders of the game and of other features. LinearSampler must be defined
#if !defined(RTGI_FORWARD)
#	define RTGI_FORWARD
#endif
#include "RTGI/Common.hlsli"

namespace RTGI
{
	Texture3D<float4> VolumeLight : register(t34);  // Made by GatherVolumeCS: light from above, and in w how much of the sky is visible

	// Without the probes' light, and when it has just been switched on, there is no volume
	bool HasVolume()
	{
		return Grids[0].Diffuse && any(Grids[0].VolumeClip[2] != 0.0);
	}

	// position is relative to the camera
	float4 SampleVolume(float3 position)
	{
		float4 from = float4(position, 1.0);
		float3 clip = float3(dot(Grids[0].VolumeClip[0], from), dot(Grids[0].VolumeClip[1], from), max(dot(Grids[0].VolumeClip[2], from), VOLUME_NEAR));
		float3 place = float3(clip.xy / clip.z * float2(0.5, -0.5) + 0.5, log2(clip.z / VOLUME_NEAR) / log2(VOLUME_FAR / VOLUME_NEAR));
		// The sampler may repeat the texture
		const float3 edge = 0.5 / float3(VOLUME_COUNTS);
		return VolumeLight.SampleLevel(LinearSampler, clamp(place, edge, 1.0 - edge), 0.0);
	}

	// Share of the sky's light that reaches the air at a position relative to the camera
	float SkyReaching(float3 position)
	{
		float reaching = 1.0;
		[branch] if (HasVolume() && HasSky())
			reaching = saturate(SampleVolume(position).w);
		return reaching;
	}
}

#endif  // __RTGI_LIGHT_VOLUME_HLSLI__
