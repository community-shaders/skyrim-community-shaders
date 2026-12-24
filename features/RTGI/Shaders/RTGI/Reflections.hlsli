#ifndef __RTGI_REFLECTIONS_HLSLI__
#define __RTGI_REFLECTIONS_HLSLI__

#include "Common/SharedData.hlsli"
#include "RTGI/Gather.hlsli"

// Reflections from the probes. A probe holds the light around it at the width of a narrow lobe, and beside it
// the share of the sky in sight: the sky's own light comes from a filtered cube map, which is sharp and always up to
// date. What surrounds the probes counts as far away. They are too coarse to tell where a reflection hits: looking for
// that point leaves seams wherever their distances jump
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

	// A cubic spline between a probe's texels, from four linear taps: straight lines between them would show
	float4 ProbeRadiance(uint2 tile, float3 direction)
	{
		float2 size = float2(AtlasTiles() * RADIANCE_TILE);
		float2 low = float2(tile * RADIANCE_TILE), high = low + float(RADIANCE_TILE - 1);
		float2 place = AtlasUV(tile, RADIANCE_TILE, RADIANCE_TEXELS, direction) * size - 0.5;
		float2 corner = floor(place), f = place - corner, g = 1.0 - f;
		float2 w0 = g * g * g / 6.0, w1 = 2.0 / 3.0 - 0.5 * f * f * (2.0 - f), w3 = f * f * f / 6.0;
		float2 near = w0 + w1, far = 1.0 - near;
		float2 a = (clamp(corner - 1.0 + w1 / near, low, high) + 0.5) / size;
		float2 b = (clamp(corner + 1.0 + w3 / far, low, high) + 0.5) / size;
		return near.y * (near.x * RadianceAtlas.SampleLevel(LinearClampSampler, a, 0) + far.x * RadianceAtlas.SampleLevel(LinearClampSampler, float2(b.x, a.y), 0)) +
		       far.y * (near.x * RadianceAtlas.SampleLevel(LinearClampSampler, float2(a.x, b.y), 0) + far.x * RadianceAtlas.SampleLevel(LinearClampSampler, b, 0));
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
			weights[i] = 0.0;
			if (Usable(ProbeInfo[probe]))
				weights[i] = ProbeWeight(tiles[i], probePosition, surface, position, normal, spacing) * CornerWeight(alpha, offset);
			weightSum += weights[i];
		}
		light = 0.0;
		if (weightSum <= 0.0)
			return false;

		[loop] for (i = 0; i < 8; i++)
		{
			if (weights[i] == 0.0)
				continue;
			float weight = weights[i] / weightSum;
			if (wide < 1.0)
				light += weight * (1.0 - wide) * ProbeRadiance(tiles[i], direction);
			if (wide > 0.0)
				light += weight * wide * BroadAtlas.SampleLevel(LinearClampSampler, AtlasUV(tiles[i], IRRADIANCE_TILE, IRRADIANCE_TEXELS, direction), 0);
		}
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

		// Where the lobe's width lies between those of the two a probe holds: cosine powers of RADIANCE_SHARPNESS and 1
		static const float NARROW = rsqrt(RADIANCE_SHARPNESS + 1.0), BROAD = 0.7071068;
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
