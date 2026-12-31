#ifndef __RTGI_WATER_REFLECTIONS_HLSLI__
#define __RTGI_WATER_REFLECTIONS_HLSLI__

// What water reflects of its surroundings, for WaterCompositeCS.hlsl
#define WATER
#include "RTGI/ReflectionRays.hlsli"

namespace RTGI
{
	Texture2D<float4> WaterSamples : register(t14);
	Texture2D<float> WaterRanges : register(t38);  // Per area, the distance of what its ray hit
	Texture2D<uint2> WaterRest : register(t39);    // Per area, the pixel with the ray, see PackRest

	// Mean of the samples of the four areas around a place on screen, in pixels, from those on the same plane. range is the distance of what they
	// show, where near things count more, and shown the share of the areas with a sample. False without any
	bool SampleWater(float2 at, Reflector reflector, out float4 light, out float range, out float shown)
	{
		static const float TOLERANCE = 4.0, TOLERANCE_SHARE = 0.01, LEAST = 1e-3;  // Units, share of the distance
		float tolerance = TOLERANCE + TOLERANCE_SHARE * length(reflector.position), weightSum = 0.0, near = 0.0;
		float2 place = (at - 0.5) / float(REFLECTION_AREA), share = frac(place);  // On open water the first pixel of an area has the ray
		int2 first = int2(floor(place)), areas = int2((Dimensions + REFLECTION_AREA - 1) / REFLECTION_AREA);
		light = 0.0;
		shown = 0.0;
		[loop] for (uint i = 0; i < 4; i++)
		{
			int2 corner = int2(i & 1, i >> 1), area = clamp(first + corner, 0, areas - 1);  // The last one stands in for those past the edge
			float4 found = WaterSamples[area];
			if (found.a < 0.0)
				continue;
			uint2 from = min(uint2(area) * REFLECTION_AREA + PixelOf(WaterRest[area].x & 0xFFFF), Dimensions - 1);
			if (abs(dot(ScreenPosition(from, SceneDepthTexture[from]) - reflector.position, reflector.normal)) > tolerance)
				continue;
			// Near a shore another pixel has the ray. LEAST is for where only a far one is left
			float2 away = max(1.0 - abs(float2(from) + 0.5 - at) / float(REFLECTION_AREA), 0.0);
			float weight = away.x * away.y + LEAST;
			light += weight * found;
			near += weight / max(WaterRanges[area], 1.0);
			weightSum += weight;
			// Of the areas, not of the rays, whose places change
			float2 covered = lerp(1.0 - share, share, float2(corner));
			shown += covered.x * covered.y;
		}
		range = weightSum / max(near, 1e-9);
		light /= max(weightSum, 1e-9);
		return weightSum > 0.0;
	}

	// What the rays show for a pixel of water. They treat it as flat, so this looks where flat water would show the place that
	// the wave reflects. As far as that is past the shore or the edge of the screen, the wave does not count. False if no ray is near
	bool RayReflection(uint2 pixel, Reflector reflector, float3 direction, out float4 light)
	{
		float3 up = reflector.normal;
		float range, ignored, shown;
		bool found = SampleWater(float2(pixel) + 0.5, reflector, light, range, shown);
		[branch] if (found)
		{
			// A mirror shows a place where it would be behind the surface
			float3 image = reflector.position + range * reflect(LeaveFace(direction, up), up);
			float4 clip = mul(FrameBuffer::CameraViewProj, float4(image, 1.0)), there;
			float2 at = (clip.xy / max(clip.w, 1e-3) * float2(0.5, -0.5) + 0.5) * float2(Dimensions);
			float inside = InsideScreen(at);
			[branch] if (inside > 0.0)
			{
				if (SampleWater(clamp(at, 0.5, float2(Dimensions) - 0.5), reflector, there, ignored, shown))
					light = lerp(light, there, saturate(shown) * inside);
			}
		}
		return found;
	}

	// Linear light that arrives at a pixel of water from a direction. What is near covers the light from far away: as the rays show it, or
	// else, without a ray nearby, roughly as the probes do
	float3 ReflectedByWater(uint2 pixel, float3 direction, float3 farLight)
	{
		Reflector reflector;
		LoadReflector(pixel, reflector);
		float3 view = normalize(reflector.position);
		reflector.normal *= dot(reflector.normal, view) > 0.0 ? -1.0 : 1.0;
		float4 light;
		[branch] if (!RayReflection(pixel, reflector, direction, light))
		{
			light = ReflectProbes(reflector.position + FrameBuffer::CameraPosAdjust.xyz, reflector.normal, -view, direction, 0.0);
			light.a = 1.0 - light.a;
		}
		return light.rgb + (1.0 - light.a) * farLight;
	}

	// The light from far away for water that the game draws without its cube map
	float3 FarReflectedLight(float3 direction)
	{
		return HasSky() ? FilteredSky.SampleLevel(LinearClampSampler, direction, 0.0) : FarAmbient(direction, true);
	}
}

#endif  // __RTGI_WATER_REFLECTIONS_HLSLI__
