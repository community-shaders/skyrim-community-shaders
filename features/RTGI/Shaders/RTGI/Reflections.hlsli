#ifndef __RTGI_REFLECTIONS_HLSLI__
#define __RTGI_REFLECTIONS_HLSLI__

#include "Common/SharedData.hlsli"
#include "RTGI/Gather.hlsli"

// Reflections from the probes. A probe holds the light around it at the width of a lobe of roughness 0.3, and how far
// away it comes from. A reflection starts beside the probe, not in it, so the point it hits is found first, by the
// distances the probes hold, and each is asked for the light of that point. They hold the sky only as the share of it
// in sight: its light comes from a filtered cube map, which is sharp and always up to date
namespace RTGI
{
#if defined(RTGI_FORWARD)
	Texture2D<float4> RadianceAtlas : register(t30);
	TextureCube<float4> FilteredSky : register(t56);  // Its mips stand for evenly spaced roughnesses; w what its light is multiplied by
	Texture2D<float4> BroadAtlas : register(t57);
#else
	Texture2D<float4> RadianceAtlas : register(t18);
	TextureCube<float4> FilteredSky : register(t19);
	Texture2D<float4> BroadAtlas : register(t22);  // As the radiance and the share of the sky, over a hemisphere
#endif

	static const float SKY_LAST_MIP = 5.0;
	static const float NEAREST_HIT = 3.5;

	float4 ProbeRadiance(uint2 tile, float3 direction)
	{
		return RadianceAtlas.SampleLevel(LinearClampSampler, AtlasUV(tile, DISTANCE_TILE, DISTANCE_TEXELS, direction), 0);
	}

	float ProbeReach(uint2 tile, float3 direction)
	{
		return REACH_SCALE / max(ProbeRadiance(tile, direction).w, REACH_SCALE / MAX_RAY_DISTANCE);
	}

	// Light but for the sky's, and in w the share of the sky. wide: from a probe's narrow lobe (0) to its broad one (1)
	bool ReflectCascade(uint cascade, float3 surface, float3 position, float3 normal, float3 direction, float wide, out float4 light)
	{
		float spacing = CascadeOrigin[cascade].w;
		int3 n = ProbeCounts.xyz;
		int3 base = CascadeBase[cascade].xyz;
		float3 grid = position / spacing - float3(base);
		int3 corner = clamp(int3(floor(grid)), 0, n - 2);
		float3 alpha = saturate(grid - float3(corner));

		uint2 tiles[8];
		float3 from[8];  // The surface as seen from the probe
		float weights[8];
		float weightSum = 0.0;
		uint i;
		[loop] for (i = 0; i < 8; i++)
		{
			int3 offset = int3(i & 1, (i >> 1) & 1, i >> 2);
			int3 coord = base + corner + offset;
			uint probe = ProbeIndex(cascade, RingPlace(coord));
			float3 probePosition = float3(coord) * spacing + ProbeData[probe].xyz;
			tiles[i] = ProbeTile(probe);
			from[i] = surface - probePosition;
			weights[i] = 0.0;
			if (Usable(ProbeInfo[probe]))
				weights[i] = ProbeWeight(tiles[i], probePosition, surface, position, normal, spacing) * CornerWeight(alpha, offset);
			weightSum += weights[i];
		}
		light = 0.0;
		if (weightSum <= 0.0)
			return false;

		// The point the reflection hits, on which all agree. Distances average as their inverses. From beyond the
		// probes' reach what surrounds them counts as endlessly far away
		float hit = MAX_RAY_DISTANCE;
		bool within = all(abs(grid - float3(corner) - 0.5) < 1.5);
		if (within) {
			[loop] for (uint k = 0; k < 3; k++)
			{
				float inverseSum = 0.0;
				[loop] for (i = 0; i < 8; i++)
				{
					if (weights[i] == 0.0)
						continue;
					float3 there = k == 0 ? direction : from[i] + direction * hit;
					float reach = ProbeReach(tiles[i], there);
					float range = k == 0 ? reach - dot(from[i], direction) : hit + reach - length(there);
					inverseSum += weights[i] / clamp(range, NEAREST_HIT, MAX_RAY_DISTANCE);
				}
				hit = weightSum / inverseSum;
			}
		}

		float sum = 0.0;
		[loop] for (i = 0; i < 8; i++)
		{
			if (weights[i] == 0.0)
				continue;
			float3 toHit = within ? from[i] + direction * hit : direction;
			float weight = weights[i];
			float4 seen = 0.0;
			if (wide < 1.0) {
				float4 narrow = ProbeRadiance(tiles[i], toHit);
				if (within) {
					// A probe that sees something in front of the point, or past it, knows less of its light
					float miss = length(toHit) * max(narrow.w / REACH_SCALE, 1.0 / MAX_RAY_DISTANCE) - 1.0;
					weight *= max(exp(-8.0 * miss * miss), 0.01);
				}
				float open = DistanceAtlas.SampleLevel(LinearClampSampler, AtlasUV(tiles[i], DISTANCE_TILE, DISTANCE_TEXELS, toHit), 0).z;
				seen = (1.0 - wide) * float4(narrow.rgb, open);
			}
			if (wide > 0.0) {
				seen += wide * BroadAtlas.SampleLevel(LinearClampSampler, AtlasUV(tiles[i], IRRADIANCE_TILE, IRRADIANCE_TEXELS, toHit), 0);
			}
			light += weight * seen;
			sum += weight;
		}
		light /= max(sum, 1e-30);
		return true;
	}

	// Leaves over the share that no cascade answers for
	float4 ReflectCascades(float3 position, float3 normal, float3 view, float3 direction, float wide, out float remaining)
	{
		float4 result = 0.0;
		remaining = 1.0;
		float3 biased = position + normal * NormalBias + view * ViewBias;
		[loop] for (uint cascade = 0; cascade < CascadeCount; cascade++)
		{
			float fade = CascadeFade(cascade, biased);
			float4 light;
			if (fade > 0.0 && ReflectCascade(cascade, position, biased, normal, direction, wide, light)) {
				result += remaining * fade * light;
				remaining *= 1.0 - fade;
			}
			if (remaining < 1e-3)
				break;
		}
		return result;
	}

	// Past the last cascade there is only the sky, or without one the ambient light
	float4 ReflectProbes(float3 position, float3 normal, float3 view, float3 direction, float wide)
	{
		float remaining;
		float4 result = ReflectCascades(position, normal, view, direction, wide, remaining);
		[branch] if (remaining >= 1e-3)
			result += remaining * (HasSky() ? float4(0.0, 0.0, 0.0, 1.0) : float4(FarAmbient(direction, true), 0.0));
		return result;
	}

	// The light a surface's lobe takes in from its surroundings, linear
	float3 GatherReflection(float3 position, float3 normal, float3 view, float roughness)
	{
		// A rough lobe leans from the mirror direction towards the normal
		float a = roughness * roughness;
		float sharp = saturate(1.0 - a);
		float3 direction = normalize(lerp(normal, reflect(-view, normal), saturate(sharp * (sqrt(sharp) + a))));

		// Where the lobe's width lies between those of the two a probe holds: cosine powers of 50 and 1
		static const float NARROW = 0.1400280, BROAD = 0.7071068;
		float power = max((2.0 / max(a * a, 1e-4) - 2.0) * 0.25, 1.0);
		float wide = saturate((rsqrt(power + 1.0) - NARROW) / (BROAD - NARROW));

		float4 light = ReflectProbes(position, normal, view, direction, wide);
		if (light.w > 0.0) {
			float4 sky = FilteredSky.SampleLevel(LinearClampSampler, direction, roughness * SKY_LAST_MIP);
			light.rgb += light.w * sky.rgb * sky.w;
		}
		return light.rgb;
	}
}

#endif  // __RTGI_REFLECTIONS_HLSLI__
