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

	float3 ProbeRadiance(uint2 tile, float3 direction, uint level)
	{
		return RadianceAtlas.SampleLevel(LinearClampSampler, ReflectionUV(tile, direction, level), level);
	}

	// Visibility of the sky and distance of what a probe sees in a direction
	float2 ProbeReach(uint2 tile, float3 direction)
	{
		float2 seen = ReachAtlas.SampleLevel(LinearClampSampler, ReflectionUV(tile, direction, 0), 0);
		return float2(seen.x, DecodeReach(seen.y));
	}

	// Parallax: a reflected ray starts at the surface and not in the probe. Returns the point it hits, relative to the probe,
	// by following the distances that the probe stored, from the widest lobe to the narrowest. from is the surface relative to
	// the probe. Every probe searches alone: where one sees an edge and the next one what is behind it, the mean of their
	// distances lies in empty space, and would bend the picture around the edge. The ray is known to hit nothing before empty
	float3 ProbeHit(uint2 tile, float3 from, float3 direction, float empty)
	{
		static const float NEAREST_HIT = 3.5;
		float3 there = direction;
		float hit = -dot(from, direction);
		[unroll] for (int level = RADIANCE_LEVELS - 1; level >= 0; level--)
		{
			hit += DecodeReach(ReachAtlas.SampleLevel(LinearClampSampler, ReflectionUV(tile, there, level), level).y);
			hit = clamp(hit, max(NEAREST_HIT, empty), MAX_RAY_DISTANCE);
			there = from + direction * hit;
			hit -= length(there);
		}
		return there;
	}

	// Radiance in xyz, and in w the visibility of the sky, whose light the reflection maps leave out. sky is that of level 0
	float4 ProbeReflection(uint2 tile, float3 direction, uint level, float sky)
	{
		[branch] if (level != 0 && HasSky())
			sky = ReachAtlas.SampleLevel(LinearClampSampler, ReflectionUV(tile, direction, level), level).x;
		return float4(ProbeRadiance(tile, direction, level), sky);
	}

	// What the probes of a cell contribute, see ReflectGrid. known receives their share
	float4 ReflectCell(GridCell at, float3 surface, float3 normal, float3 direction, float level, float empty, out float known)
	{
		// The reflection maps are used up to their last level, and beyond it the irradiance map fades in
		float wide = saturate(level - float(RADIANCE_LEVELS - 1));
		uint sharper = min(uint(level), RADIANCE_LEVELS - 2);
		float blend = min(level - float(sharper), 1.0);
		known = 0.0;
		if (at.share <= 0.0)
			return 0.0;
		uint2 tiles[8];
		float3 from[8];  // The surface as seen from the probe
		float weights[8];
		float weightSum = 0.0;
		Knowledge cell = (Knowledge)0;
		uint i;
		[loop] for (i = 0; i < 8; i++)
		{
			int3 offset = CellCorner(i), coord = at.corner + offset;
			uint probe = FindProbe(coord, at.grid), info = ProbeInfo[probe];
			float3 probePosition = float3(coord) * at.spacing + UnpackOffset(ProbeOffset[probe], at.spacing);
			tiles[i] = ProbeTile(probe);
			from[i] = surface - probePosition;
			weights[i] = cell.Add(info, CornerWeight(at.alpha, offset));
			if (weights[i] > 0.0)
				weights[i] *= ProbeWeight(info, tiles[i], probePosition, surface, at.position, normal, at.spacing);
			weightSum += weights[i];
		}
		if (weightSum <= 0.0)
			return 0.0;
		known = at.share * cell.ShareOnScreen();

		// Each probe costs up to 8 texture samples below. Leaves out those that hardly count, which are most behind walls and
		// near the faces of a cell. All lose the same weight, so that none drops out with a visible step
		static const float LEAST_SHARE = 0.01;
		float least = weightSum * LEAST_SHARE;
		weightSum = 0.0;
		[unroll] for (i = 0; i < 8; i++)
		{
			weights[i] = max(weights[i] - least, 0.0);
			weightSum += weights[i];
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
					// A probe whose search did not settle knows less of the light
					static const float LEAST = 0.01, STRICTNESS = 8.0;
					float3 there = ProbeHit(tiles[i], from[i], direction, empty);
					float2 seen = ProbeReach(tiles[i], there);
					float miss = length(there) / seen.y - 1.0, weight = weights[i] * max(exp(-STRICTNESS * miss * miss), LEAST);
					[branch] if (blend < 1.0)
						narrow += weight * (1.0 - blend) * ProbeReflection(tiles[i], there, sharper, seen.x);
					[branch] if (blend > 0.0)
						narrow += weight * blend * ProbeReflection(tiles[i], there, sharper + 1, seen.x);
					narrowSum += weight;
				}
				if (wide > 0.0)
					broad += weights[i] * ProbeIrradiance(tiles[i], direction, from[i], at.spacing);
			}
		}
		broad /= weightSum;
		return known * ((1.0 - wide) * narrow / max(narrowSum, 1e-30) + float4(wide * broad * broad, 0.0));
	}

	// Radiance in xyz, and in w the visibility of the sky, whose light is left out. level selects the width of the lobe, from
	// the narrowest (0) to IRRADIANCE_LEVEL. remaining receives the share that the probes do not know
	float4 ReflectGrid(float3 surface, float3 normal, float3 view, float3 direction, float level, float empty, out float remaining)
	{
		GridPair grids = FindGrids(surface);
		float4 result = 0.0;
		remaining = 1.0;
		[loop] for (uint g = 0; g < grids.count; g++)
		{
			float known;
			result += ReflectCell(CellOf(grids, g, surface, normal, view), surface, normal, direction, level, empty, known);
			remaining -= known;
		}
		remaining = max(remaining, 0.0);
		return result;
	}

	// The same with the sky, or the ambient light without one, for what the probes do not know.  empty: length of a ray that has hit nothing yet
	float4 ReflectProbes(float3 position, float3 normal, float3 view, float3 direction, float level, float empty = 0.0)
	{
		float remaining;
		float4 result = ReflectGrid(position, normal, view, direction, level, empty, remaining);
		[branch] if (remaining >= 1e-3)
			result += HasSky() ? float4(0.0, 0.0, 0.0, remaining) : float4(remaining * FarAmbient(direction, true), 0.0);
		return result;
	}

	// Share of a reflection that is traced from the surface instead of taken from the probes, see MirrorRays.hlsli. Rays are for
	// surfaces smoother than the probes' sharpest lobe can show, which is as wide as that of roughness 0.18
	float RayShare(float roughness)
	{
		static const float ROUGHEST = 0.2, FADE = 0.05;
		return saturate((ROUGHEST - roughness) / FADE);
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

		// The blend of two neighbouring levels that comes closest to the GGX lobe, fitted to random surroundings. It counts the
		// blur between texels too. Level 0 is as wide as the lobe of the roughness SHARPEST, and stands in for all below it
		static const float SHARPEST = 0.18, BEND = 1.25;
		float x = saturate((roughness - SHARPEST) / (1.0 - SHARPEST));
		float level = IRRADIANCE_LEVEL * x * (1.0 + BEND) / (1.0 + BEND * x);

		float4 light = ReflectProbes(position, normal, view, direction, level);
		if (light.w > 0.0) {
			float4 sky = FilteredSky.SampleLevel(LinearClampSampler, direction, roughness * LAST_CUBE_MIP);
			light.rgb += light.w * sky.rgb * sky.w;
		}
		return light.rgb;
	}
}

#endif  // __RTGI_REFLECTIONS_HLSLI__
