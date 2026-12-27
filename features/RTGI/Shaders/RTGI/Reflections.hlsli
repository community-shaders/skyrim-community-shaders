#ifndef __RTGI_REFLECTIONS_HLSLI__
#define __RTGI_REFLECTIONS_HLSLI__

#include "RTGI/FarField.hlsli"
#include "RTGI/Gather.hlsli"

// Reflections from the probes. The radiance atlas stores each probe's surroundings filtered by a narrow lobe, and the reach
// atlas how far away they are and how much of them is sky. The sky's own light comes from a filtered cube map, which is
// sharper and always current. Rough surfaces use the irradiance map, whose lobe is the hemisphere
namespace RTGI
{
#if defined(RTGI_FORWARD)
	Texture2D<float3> RadianceAtlas : register(t30);
	TextureCube<float4> FilteredSky : register(t56);  // Mips are evenly spaced in roughness. w: intensity setting
	Texture2D<unorm float2> ReachAtlas : register(t57);
#else
	Texture2D<float3> RadianceAtlas : register(t18);
	TextureCube<float4> FilteredSky : register(t19);
	Texture2D<unorm float2> ReachAtlas : register(t22);  // Visibility of the sky, and the distance, see EncodeReach
#endif

	// Bicubic B-spline sample from four bilinear taps. Bilinear filtering alone shows the texels
	float3 ProbeRadiance(uint2 tile, float3 direction)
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

	// Visibility of the sky and distance of what a probe sees in a direction
	float2 ProbeReach(uint2 tile, float3 direction)
	{
		float2 seen = ReachAtlas.SampleLevel(LinearClampSampler, AtlasUV(tile, RADIANCE_TILE, RADIANCE_TEXELS, direction), 0);
		return float2(seen.x, DecodeReach(seen.y));
	}

	// Radiance in xyz, and in w the visibility of the sky, whose light is left out of the narrow lobe. wide blends from the
	// narrow lobe (0) to the hemisphere (1). remaining receives the share that the probes do not know
	float4 ReflectGrid(float3 surface, float3 normal, float3 view, float3 direction, float wide, out float remaining)
	{
		float3 position = surface + normal * NormalBias + view * ViewBias;
		float share = GridFade(position);
		remaining = 1.0;
		if (share <= 0.0)
			return 0.0;
		float3 alpha;
		int3 corner = GridCorner(position, alpha);
		uint2 tiles[8];
		float3 from[8];  // The surface as seen from the probe
		float weights[8];
		float weightSum = 0.0;
		Knowledge cell = (Knowledge)0;
		uint i;
		[loop] for (i = 0; i < 8; i++)
		{
			int3 offset = CellCorner(i), coord = corner + offset;
			uint probe = FindProbe(coord), info = ProbeInfo[probe];
			float3 probePosition = float3(coord) * Spacing + ProbeData[probe].xyz;
			tiles[i] = ProbeTile(probe);
			from[i] = surface - probePosition;
			weights[i] = cell.Add(info, CornerWeight(alpha, offset));
			if (weights[i] > 0.0)
				weights[i] *= ProbeWeight(info, tiles[i], probePosition, surface, position, normal);
			weightSum += weights[i];
		}
		if (weightSum <= 0.0)
			return 0.0;
		share *= cell.Share();
		remaining = 1.0 - share;

		// Parallax: the reflected ray starts at the surface and not in the probe. Finds the point it hits, on which the probes
		// agree, by following the distances they stored
		float hit = MAX_RAY_DISTANCE;
		[branch] if (wide < 1.0)
		{
			static const uint STEPS = 3;
			static const float NEAREST_HIT = 3.5;
			[loop] for (uint k = 0; k < STEPS; k++)
			{
				float inverseSum = 0.0;
				[loop] for (i = 0; i < 8; i++)
				{
					[branch] if (weights[i] > 0.0)
					{
						float3 there = k == 0 ? direction : from[i] + direction * hit;
						float reach = ProbeReach(tiles[i], there).y;
						float range = k == 0 ? reach - dot(from[i], direction) : hit + reach - length(there);
						inverseSum += weights[i] / clamp(range, NEAREST_HIT, MAX_RAY_DISTANCE);
					}
				}
				hit = weightSum / inverseSum;
			}
		}

		float4 narrow = 0.0;
		float3 broad = 0.0;
		float narrowSum = 0.0;
		[loop] for (i = 0; i < 8; i++)
		{
			[branch] if (weights[i] > 0.0)
			{
				[branch] if (wide < 1.0)
				{
					// A probe that sees something in front of the point, or past it, knows less of its light
					static const float LEAST = 0.01, STRICTNESS = 8.0;
					float3 there = from[i] + direction * hit;
					float2 seen = ProbeReach(tiles[i], there);
					float miss = length(there) / seen.y - 1.0, weight = weights[i] * max(exp(-STRICTNESS * miss * miss), LEAST);
					narrow += weight * float4(ProbeRadiance(tiles[i], there), seen.x);
					narrowSum += weight;
				}
				if (wide > 0.0)
					broad += weights[i] * IrradianceRoot(IrradianceAtlas.SampleLevel(LinearClampSampler, AtlasUV(tiles[i], IRRADIANCE_TILE, IRRADIANCE_TEXELS, direction), 0).rgb);
			}
		}
		broad /= weightSum;
		return share * ((1.0 - wide) * narrow / max(narrowSum, 1e-30) + float4(wide * broad * broad, 0.0));
	}

	// The same with the sky, or the ambient light without one, for what the probes do not know. GatherReflection adds
	// a share of the ambient light, which is not filled in a second time
	float4 ReflectProbes(float3 position, float3 normal, float3 view, float3 direction, float wide)
	{
		float remaining;
		float4 result = ReflectGrid(position, normal, view, direction, wide, remaining);
		[branch] if (remaining >= 1e-3)
			result += HasSky() ? float4(0.0, 0.0, 0.0, remaining) : float4(max(remaining - SurfaceAmbient * wide, 0.0) * FarAmbient(direction, true), 0.0);
		return result;
	}

	// Radiance over a surface's specular lobe, linear
	float3 GatherReflection(float3 position, float3 normal, float3 view, float roughness)
	{
		// A rough lobe leans from the mirror direction towards the normal
		float a = roughness * roughness;
		float sharp = saturate(1.0 - a);
		float3 direction = normalize(lerp(normal, reflect(-view, normal), saturate(sharp * (sqrt(sharp) + a))));

		// Blend between the two stored lobes, whose cosine powers are RADIANCE_SHARPNESS and 1, by the lobe's width
		static const float NARROW = rsqrt(RADIANCE_SHARPNESS + 1.0), BROAD = 0.7071068;
		float power = max((2.0 / max(a * a, 1e-4) - 2.0) * 0.25, 1.0);
		float wide = saturate((rsqrt(power + 1.0) - NARROW) / (BROAD - NARROW));

		float4 light = ReflectProbes(position, normal, view, direction, wide);
		if (light.w > 0.0) {
			float4 sky = FilteredSky.SampleLevel(LinearClampSampler, direction, roughness * LAST_CUBE_MIP);
			light.rgb += light.w * sky.rgb * sky.w;
		}
		// The added ambient light comes from no direction, so mirrors do not show it
		return AddAmbient(light.rgb, direction, SurfaceAmbient * wide);
	}
}

#endif  // __RTGI_REFLECTIONS_HLSLI__
