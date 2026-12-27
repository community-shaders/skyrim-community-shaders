#ifndef __RTGI_REFLECTIONS_HLSLI__
#define __RTGI_REFLECTIONS_HLSLI__

#include "Common/SharedData.hlsli"
#include "RTGI/FarField.hlsli"
#include "RTGI/Gather.hlsli"

// Reflections from the probes. The radiance atlas stores each probe's surroundings filtered by a narrow lobe, with the
// sky's visibility in w. The sky's own light comes from a filtered cube map, which is sharper and always current.
// There is no parallax correction: the probe distances are too coarse for it and give seams where they jump
namespace RTGI
{
#if defined(RTGI_FORWARD)
	Texture2D<float4> RadianceAtlas : register(t30);
	TextureCube<float4> FilteredSky : register(t56);  // Mips are evenly spaced in roughness. w: intensity setting
	Texture2D<float4> BroadAtlas : register(t57);
#else
	Texture2D<float4> RadianceAtlas : register(t18);
	TextureCube<float4> FilteredSky : register(t19);
	Texture2D<float4> BroadAtlas : register(t22);  // The same as RadianceAtlas, cosine weighted over the hemisphere
#endif

	// Bicubic B-spline sample from four bilinear taps. Bilinear filtering alone shows the texels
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

	// Radiance without the sky's and in w the sky's visibility, from one grid. wide blends from the narrow lobe (0) to the
	// hemisphere (1). remaining receives the share this grid cannot provide
	float4 ReflectOne(float3 surface, float3 normal, float3 view, float3 direction, float wide, bool fine, out float remaining)
	{
		float3 position = surface + normal * NormalBias + view * ViewBias;
		float share = GridFade(position, fine);
		remaining = 1.0;
		if (share <= 0.0)
			return 0.0;
		float3 alpha;
		int3 corner = GridCorner(position, fine, alpha);
		uint2 tiles[8];
		float weights[8];
		float weightSum = 0.0;
		Knowledge cell = (Knowledge)0;
		uint i;
		[loop] for (i = 0; i < 8; i++)
		{
			int3 offset = CellCorner(i), coord = corner + offset;
			uint probe = FindProbe(coord, fine);
			uint info = ProbeInfo[probe];
			tiles[i] = ProbeTile(probe);
			weights[i] = cell.Add(probe, info, CornerWeight(alpha, offset));
			if (weights[i] > 0.0)
				weights[i] *= ProbeWeight(info, tiles[i], float3(coord) * GridSpacing(fine) + ProbeData[probe].xyz, surface, position, normal, fine);
			weightSum += weights[i];
		}
		if (weightSum <= 0.0)
			return 0.0;

		float4 light = 0.0;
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
		share *= cell.Share();
		remaining = 1.0 - share;
		return share * light;
	}

	// The same from the fine grid, with the coarse one for the remaining share
	float4 ReflectGrid(float3 surface, float3 normal, float3 view, float3 direction, float wide, out float remaining)
	{
		float4 light = ReflectOne(surface, normal, view, direction, wide, true, remaining);
		[branch] if (remaining >= 1e-3)
		{
			float left;
			light += remaining * ReflectOne(surface, normal, view, direction, wide, false, left);
			remaining *= left;
		}
		return light;
	}

	// The same with the sky, or the ambient light without one, for what neither grid can provide. GatherReflection adds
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
