#ifndef __RTGI_REFLECTIONS_HLSLI__
#define __RTGI_REFLECTIONS_HLSLI__

#include "RTGI/FarField.hlsli"
#include "RTGI/Gather.hlsli"

// Reflections from the probes. The radiance atlas stores each probe's surroundings filtered by lobes of three widths, one
// per mip, and the reach atlas how far away they are and how much of them is sky. The sky's own light comes from a filtered
// cube map, which is sharper and always current. The irradiance map, whose lobe is the hemisphere, continues the levels for
// the roughest surfaces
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

	static const float IRRADIANCE_LEVEL = RADIANCE_LEVELS;

	float2 ReflectionUV(uint2 tile, float3 direction, uint level)
	{
		uint side = RADIANCE_TILE >> level;
		return AtlasUV(tile, side, side - 2, direction);
	}

	// Bicubic B-spline sample from four bilinear taps. Bilinear filtering alone shows the texels
	float3 ProbeRadiance(uint2 tile, float3 direction, uint level)
	{
		uint side = RADIANCE_TILE >> level;
		float2 size = float2(AtlasTiles() * side);
		float2 low = float2(tile * side), high = low + float(side - 1);
		float2 place = ReflectionUV(tile, direction, level) * size - 0.5;
		float2 corner = floor(place), f = place - corner, g = 1.0 - f;
		float2 w0 = g * g * g / 6.0, w1 = 2.0 / 3.0 - 0.5 * f * f * (2.0 - f), w3 = f * f * f / 6.0;
		float2 near = w0 + w1, far = 1.0 - near;
		float2 a = (clamp(corner - 1.0 + w1 / near, low, high) + 0.5) / size;
		float2 b = (clamp(corner + 1.0 + w3 / far, low, high) + 0.5) / size;
		return near.y * (near.x * RadianceAtlas.SampleLevel(LinearClampSampler, a, level) + far.x * RadianceAtlas.SampleLevel(LinearClampSampler, float2(b.x, a.y), level)) +
		       far.y * (near.x * RadianceAtlas.SampleLevel(LinearClampSampler, float2(a.x, b.y), level) + far.x * RadianceAtlas.SampleLevel(LinearClampSampler, b, level));
	}

	// Visibility of the sky and distance of what a probe sees in a direction
	float2 ProbeReach(uint2 tile, float3 direction)
	{
		float2 seen = ReachAtlas.SampleLevel(LinearClampSampler, ReflectionUV(tile, direction, 0), 0);
		return float2(seen.x, DecodeReach(seen.y));
	}

	// Radiance in xyz, and in w the visibility of the sky, whose light the reflection maps leave out. sky is that of level 0
	float4 ProbeReflection(uint2 tile, float3 direction, uint level, float sky)
	{
		[branch] if (level != 0 && HasSky())
			sky = ReachAtlas.SampleLevel(LinearClampSampler, ReflectionUV(tile, direction, level), level).x;
		return float4(ProbeRadiance(tile, direction, level), sky);
	}

	// Radiance in xyz, and in w the visibility of the sky, whose light is left out. level selects the width of the lobe, from
	// the narrowest (0) to IRRADIANCE_LEVEL. remaining receives the share that the probes do not know
	float4 ReflectGrid(float3 surface, float3 normal, float3 view, float3 direction, float level, out float remaining)
	{
		// The reflection maps are used up to their last level, and beyond it the irradiance map fades in
		float wide = saturate(level - float(RADIANCE_LEVELS - 1));
		uint sharper = min(uint(level), RADIANCE_LEVELS - 2);
		float blend = min(level - float(sharper), 1.0);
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

		// Each probe costs up to 14 texture samples below. Leaves out those that hardly count, which are most behind walls and
		// near the faces of a cell. All lose the same weight, so that none drops out with a visible step
		static const float LEAST_SHARE = 0.01;
		float least = weightSum * LEAST_SHARE;
		weightSum = 0.0;
		[unroll] for (i = 0; i < 8; i++)
		{
			weights[i] = max(weights[i] - least, 0.0);
			weightSum += weights[i];
		}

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
					[branch] if (blend < 1.0)
						narrow += weight * (1.0 - blend) * ProbeReflection(tiles[i], there, sharper, seen.x);
					[branch] if (blend > 0.0)
						narrow += weight * blend * ProbeReflection(tiles[i], there, sharper + 1, seen.x);
					narrowSum += weight;
				}
				if (wide > 0.0)
					broad += weights[i] * ProbeIrradiance(tiles[i], direction, from[i]);
			}
		}
		broad /= weightSum;
		return share * ((1.0 - wide) * narrow / max(narrowSum, 1e-30) + float4(wide * broad * broad, 0.0));
	}

	// The same with the sky, or the ambient light without one, for what the probes do not know. GatherReflection adds
	// a share of the ambient light, which is not filled in a second time
	float4 ReflectProbes(float3 position, float3 normal, float3 view, float3 direction, float level)
	{
		float remaining, wide = level / IRRADIANCE_LEVEL;
		float4 result = ReflectGrid(position, normal, view, direction, level, remaining);
		[branch] if (remaining >= 1e-3)
			result += HasSky() ? float4(0.0, 0.0, 0.0, remaining) : float4(max(remaining - SurfaceAmbient * wide, 0.0) * FarAmbient(direction, true), 0.0);
		return result;
	}

	// The middle of a specular lobe. If rough, it leans from the mirror direction towards the normal
	float3 LobeDirection(float3 normal, float3 view, float roughness)
	{
		float a = roughness * roughness, sharp = saturate(1.0 - a);
		return normalize(lerp(normal, reflect(-view, normal), saturate(sharp * (sqrt(sharp) + a))));
	}

	// Solid angle that two cones share, relative to a hemisphere, from the cosines of their half angles and the angle between
	// their axes [Oat and Sander 2007, "Ambient Aperture Lighting"]
	float SharedCone(float cosine0, float cosine1, float between)
	{
		float angle0 = acos(cosine0), angle1 = acos(cosine1), inside = abs(angle0 - angle1);
		return smoothstep(0.0, 1.0, saturate(1.0 - (between - inside) / max(angle0 + angle1 - inside, 1e-4))) * (1.0 - max(cosine0, cosine1));
	}

	// Share of a specular lobe that nearby occluders leave open, relative to a surface without any. open is the bent normal.
	// It and the visibility describe a cone of open directions [Jimenez et al. 2016]. Without occluders that is the hemisphere
	// around the normal
	float LobeVisibility(float3 open, float visibility, float3 normal, float3 direction, float roughness)
	{
		static const float SHARPEST = 0.01, FEW = 1e-3;
		float square = roughness * roughness, lobe = exp2(-3.32193 * max(square * square, SHARPEST));
		float2 between = acos(clamp(float2(dot(open, direction), dot(normal, direction)), -1.0, 1.0));
		float ratio = saturate((SharedCone(sqrt(saturate(1.0 - visibility)), lobe, between.x) + FEW) / (SharedCone(0.0, lobe, between.y) + FEW));
		// The bent normal does not know the normal map, so the ratio is not 1 for a surface without occluders
		return lerp(1.0, ratio, saturate((1.0 - visibility) * 10.0));
	}

	// Radiance over a surface's specular lobe, linear
	float3 GatherReflection(float3 position, float3 normal, float3 view, float roughness)
	{
		float3 direction = LobeDirection(normal, view, roughness);

		// The blend of two neighbouring levels that comes closest to the GGX lobe, fitted to random surroundings. Below
		// SHARPEST the lobe is narrower than that of level 0
		static const float SHARPEST = 0.2, BEND = 0.75;
		float x = saturate((roughness - SHARPEST) / (1.0 - SHARPEST));
		float level = IRRADIANCE_LEVEL * x * (1.0 + BEND) / (1.0 + BEND * x);

		float4 light = ReflectProbes(position, normal, view, direction, level);
		if (light.w > 0.0) {
			float4 sky = FilteredSky.SampleLevel(LinearClampSampler, direction, roughness * LAST_CUBE_MIP);
			light.rgb += light.w * sky.rgb * sky.w;
		}
		// The added ambient light comes from no direction, so mirrors do not show it
		return AddAmbient(light.rgb, direction, SurfaceAmbient * level / IRRADIANCE_LEVEL);
	}
}

#endif  // __RTGI_REFLECTIONS_HLSLI__
