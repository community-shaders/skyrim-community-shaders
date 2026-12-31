#ifndef __RTGI_REFLECTIONS_HLSLI__
#define __RTGI_REFLECTIONS_HLSLI__

#include "RTGI/FarField.hlsli"
#include "RTGI/Gather.hlsli"
#include "RTGI/Harmonics.hlsli"

// Reflections from the probes. The coefficients of Harmonics.hlsli give the light of a probe's surroundings, filtered by the lobe of the
// surface, and how much of them is sky. The sky's own light comes from a filtered cube map, which is sharper and always
// current. All probes are read in the direction of the reflection, as if everything were far away
namespace RTGI
{
	StructuredBuffer<uint4> ProbeHarmonics : register(t68);

	// Radiance in xyz, and in w the visibility of the sky, whose light is left out, from the terms of a lobe. Black before the
	// first fit
	float4 ProbeReflection(uint probe, float terms[HARMONICS])
	{
		uint first = probe * HARMONIC_WORDS;
		uint4 last = ProbeHarmonics[first + HARMONIC_WORDS - 1];
		float4 sum = terms[HARMONICS - 1] * f16tof32(last);
		[unroll] for (uint i = 0; i < HARMONIC_GROUPS; i++)
		{
			float4 even = float4(terms[8 * i], terms[8 * i + 2], terms[8 * i + 4], terms[8 * i + 6]);
			float4 odd = float4(terms[8 * i + 1], terms[8 * i + 3], terms[8 * i + 5], terms[8 * i + 7]);
			[unroll] for (uint channel = 0; channel < 4; channel++)
			{
				uint4 word = ProbeHarmonics[first + 4 * i + channel];
				sum[channel] += dot(even, f16tof32(word)) + dot(odd, f16tof32(word >> 16));
			}
		}
		float4 light = last.x & HARMONICS_FITTED ? exp(sum) : 0.0;
		return float4(light.rgb, min(light.w, 1.0));
	}

	// The visibility of the sky alone, for a third of the reads. Open before the first fit
	float ProbeOpenness(uint probe, float terms[HARMONICS])
	{
		uint first = probe * HARMONIC_WORDS;
		uint4 last = ProbeHarmonics[first + HARMONIC_WORDS - 1];
		float sum = terms[HARMONICS - 1] * f16tof32(last.w);
		[unroll] for (uint i = 0; i < HARMONIC_GROUPS; i++)
		{
			uint4 word = ProbeHarmonics[first + 4 * i + 3];
			sum += dot(float4(terms[8 * i], terms[8 * i + 2], terms[8 * i + 4], terms[8 * i + 6]), f16tof32(word));
			sum += dot(float4(terms[8 * i + 1], terms[8 * i + 3], terms[8 * i + 5], terms[8 * i + 7]), f16tof32(word >> 16));
		}
		return last.x & HARMONICS_FITTED ? min(exp(sum), 1.0) : 1.0;
	}

	// How much the probe at a corner of a cell counts for a surface
	float WeighProbe(GridCell at, uint corner, float3 surface, float3 normal, inout Knowledge cell, out uint probe)
	{
		int3 offset = CellCorner(corner), coord = at.corner + offset;
		probe = FindProbe(coord, at.grid);
		uint info = ProbeInfo[probe];
		float weight = cell.Add(info, CornerWeight(at.alpha, offset));
		if (weight > 0.0)
			weight *= ProbeWeight(info, ProbeTile(probe), float3(coord) * at.spacing + UnpackOffset(ProbeOffset[probe], at.spacing), surface, at.position, normal, at.spacing);
		return weight;
	}

	// The probes of a cell with their weights, whose sum is 1. Returns the share of the light that they know, 0 for none. missing receives
	// that of probes without light yet
	float WeighProbes(GridCell at, float3 surface, float3 normal, out uint probes[8], out float weights[8], out float missing)
	{
		uint i;
		missing = 0.0;
		[unroll] for (i = 0; i < 8; i++)
		{
			probes[i] = 0;
			weights[i] = 0.0;
		}
		if (at.share <= 0.0)
			return 0.0;
		float weightSum = 0.0;
		Knowledge cell = (Knowledge)0;
		[loop] for (i = 0; i < 8; i++)
		{
			uint probe;
			weights[i] = WeighProbe(at, i, surface, normal, cell, probe);
			probes[i] = probe;
			weightSum += weights[i];
		}
		missing = at.share * cell.MissingOnScreen();
		if (weightSum <= 0.0)
			return 0.0;

		// Leaves out those that hardly count, which are most behind walls and near the faces of a cell. All lose the same weight,
		// so that none drops out with a visible step
		static const float LEAST_SHARE = 0.01;
		float least = weightSum * LEAST_SHARE;
		weightSum = 0.0;
		[unroll] for (i = 0; i < 8; i++)
		{
			weights[i] = max(weights[i] - least, 0.0);
			weightSum += weights[i];
		}
		[unroll] for (i = 0; i < 8; i++)
			weights[i] /= weightSum;
		return at.share * cell.ShareOnScreen();
	}

	// The middle of a specular lobe. If rough, it leans from the mirror direction towards the normal
	float3 LobeDirection(float3 normal, float3 view, float roughness)
	{
		float a = roughness * roughness, sharp = saturate(1.0 - a);
		return normalize(lerp(normal, reflect(-view, normal), saturate(sharp * (sqrt(sharp) + a))));
	}

	// What the probes of a cell contribute, see ReflectGrid. known receives their share, and missing that of probes without light yet
	float4 ReflectCell(GridCell at, float3 surface, float3 normal, float terms[HARMONICS], out float known, out float missing)
	{
		uint probes[8];
		float weights[8];
		known = WeighProbes(at, surface, normal, probes, weights, missing);
		if (known <= 0.0)
			return 0.0;
		float4 light = 0.0;
		[loop] for (uint i = 0; i < 8; i++)
		{
			[branch] if (weights[i] > 0.0)
				light += weights[i] * ProbeReflection(probes[i], terms);
		}
		return known * light;
	}

	// Radiance in xyz, and in w the visibility of the sky, whose light is left out. direction is that of a mirror. remaining
	// receives the share that the probes do not know
	float4 ReflectGrid(float3 surface, float3 normal, float3 view, float3 direction, float roughness, out float remaining)
	{
		roughness = max(roughness, HARMONIC_ROUGHNESS);
		float terms[HARMONICS];
		HarmonicTerms(direction, normal, roughness, terms);
		GridPair grids = FindGrids(surface);
		float4 result = 0.0;
		remaining = 1.0;
		[loop] for (uint g = 0; g < grids.count; g++)
		{
			float known, missing;
			result += ReflectCell(CellOf(grids, g, surface, normal, view), surface, normal, terms, known, missing);
#if !defined(WITHOUT_FAR_FIELD)
			[branch] if (missing > 0.001)
			{
				result += missing * LightAround(direction, roughness);
				remaining -= missing;
			}
#endif
			remaining -= known;
		}
		remaining = max(remaining, 0.0);
		return result;
	}

	// Share of a reflection that rays give, see MirrorRays.hlsli. The rest comes from the probes
	float RayShare(float roughness)
	{
		static const float ROUGHEST = 0.6, FADE = 0.1;
		return saturate((ROUGHEST - roughness) / FADE);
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

	// The same, where what the probes do not know is sky, or the ambient light without one
	float4 ReflectProbes(float3 position, float3 normal, float3 view, float3 direction, float roughness)
	{
		float remaining;
		float4 light = ReflectGrid(position, normal, view, direction, roughness, remaining);
		[branch] if (remaining >= 1e-3)
			light += HasSky() ? float4(0.0, 0.0, 0.0, remaining) : float4(remaining * FarAmbient(direction, true), 0.0);
		return light;
	}

	// Light of the probes for a surface's specular lobe, and in w the visibility of the sky, whose light is left out
	float4 ReflectLobe(float3 position, float3 normal, float3 view, float roughness)
	{
		return ReflectProbes(position, normal, view, reflect(-view, normal), roughness);
	}

	// Radiance over a surface's specular lobe, linear
	float3 GatherReflection(float3 position, float3 normal, float3 view, float roughness)
	{
		float4 light = ReflectLobe(position, normal, view, roughness);
		if (light.w > 0.0) {
			float4 sky = FilteredSky.SampleLevel(LinearClampSampler, LobeDirection(normal, view, roughness), roughness * LAST_CUBE_MIP);
			light.rgb += light.w * sky.rgb * sky.w;
		}
		return light.rgb;
	}
}

#endif  // __RTGI_REFLECTIONS_HLSLI__
