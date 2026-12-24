#ifndef __RTGI_GATHER_HLSLI__
#define __RTGI_GATHER_HLSLI__

#include "RTGI/Common.hlsli"
#include "RTGI/Far.hlsli"

namespace RTGI
{
#if defined(RTGI_FORWARD)
	Texture2D<float4> IrradianceAtlas : register(t50);
	Texture2D<float2> DistanceAtlas : register(t51);
	StructuredBuffer<uint> ProbeInfo : register(t52);
	StructuredBuffer<float4> ProbeData : register(t53);
#else
	Texture2D<float4> IrradianceAtlas : register(t5);
	Texture2D<float2> DistanceAtlas : register(t6);
	StructuredBuffer<uint> ProbeInfo : register(t7);
	StructuredBuffer<float4> ProbeData : register(t8);  // xyz offset from its grid position, w its moves
#endif

	// Whether a probe can answer: traced, not at rest, and not inside geometry
	bool Usable(uint info)
	{
		return (info & PROBE_TRACED) && !(info & PROBE_INACTIVE) && (info & PROBE_BACKFACES) <= RAYS_PER_PROBE / 4;
	}

	// How much a probe counts for a surface, but for its place in the cell
	float ProbeWeight(uint2 tile, float3 probePosition, float3 surface, float3 position, float3 normal, float spacing)
	{
		// Facing the probe, from the surface itself rather than the biased point
		float3 fromSurface = probePosition - surface;
		float facing = (dot(fromSurface, normal) / max(length(fromSurface), 1e-2) + 1.0) * 0.5;
		float weight = facing * facing + 0.2;

		// Chebyshev's bound on what of the probe's surroundings lies beyond the point. It never quite rules a
		// probe out: where none sees the point, all share it
		float3 toProbe = (probePosition - position) / spacing;
		float range = max(length(toProbe), 1e-4);
		float2 moments = DistanceAtlas.SampleLevel(LinearClampSampler, AtlasUV(tile, DISTANCE_TILE, DISTANCE_TEXELS, -toProbe / range), 0);
		if (range > moments.x) {
			float variance = abs(moments.y - moments.x * moments.x);
			float beyond = range - moments.x;
			float bound = variance / max(variance + beyond * beyond, 1e-8);
			weight *= max(bound * bound * bound, 0.05);
		}

		// Small weights fall off faster: fewer faint leaks
		static const float CRUSH = 0.2;
		if (weight < CRUSH)
			weight *= weight * weight / (CRUSH * CRUSH);
		return weight;
	}

	// The probe's place in the cell. No corner is quite left out
	float CornerWeight(float3 alpha, int3 offset)
	{
		float3 trilinear = max(lerp(1.0 - alpha, alpha, float3(offset)), 0.001);
		return trilinear.x * trilinear.y * trilinear.z;
	}

	// How much a cascade answers for a point before the next one does. The fade is measured from the point the
	// cascades follow, not from the window, which moves a whole cell at a time
	float CascadeFade(uint cascade, float3 position)
	{
		float3 edges = float3((ProbeCounts.xyz >> 1) - 1) - abs(position - CascadeOrigin[cascade].xyz) / CascadeOrigin[cascade].w;
		return saturate(min(edges.x, min(edges.y, edges.z)));
	}

	bool SampleCascade(uint cascade, float3 surface, float3 position, float3 normal, out float3 irradiance)
	{
		float spacing = CascadeOrigin[cascade].w;
		int3 n = ProbeCounts.xyz;
		int3 base = CascadeBase[cascade].xyz;
		float3 grid = position / spacing - float3(base);
		int3 corner = clamp(int3(floor(grid)), 0, n - 2);
		float3 alpha = saturate(grid - float3(corner));

		float3 sum = 0.0;
		float weightSum = 0.0;
		uint usable = 0;
		[loop] for (uint i = 0; i < 8; i++)
		{
			int3 offset = int3(i & 1, (i >> 1) & 1, i >> 2);
			int3 coord = base + corner + offset;
			uint probe = ProbeIndex(cascade, RingPlace(coord));
			if (!Usable(ProbeInfo[probe]))
				continue;
			usable++;
			float3 probePosition = float3(coord) * spacing + ProbeData[probe].xyz;
			uint2 tile = ProbeTile(probe);
			float weight = ProbeWeight(tile, probePosition, surface, position, normal, spacing) * CornerWeight(alpha, offset);

			// Probes blend by the square root of their light
			float3 stored = IrradianceAtlas.SampleLevel(LinearClampSampler, AtlasUV(tile, IRRADIANCE_TILE, IRRADIANCE_TEXELS, normal), 0).rgb;
			sum += weight * pow(max(stored, 0.0), IRRADIANCE_GAMMA * 0.5);
			weightSum += weight;
		}
		irradiance = sum / max(weightSum, 1e-30);
		irradiance *= irradiance;
		// A cell with probes answers for itself even when they hardly see the point: a coarser cascade would
		// only bring light from further away, through the walls between
		return usable > 0 && weightSum > 0.0;
	}

	// Mean radiance over a surface's hemisphere, cosine weighted: the finest cascade that holds it, faded into
	// the next towards its edge, and the last into the light from beyond
	float3 GatherIrradiance(float3 position, float3 normal, float3 view)
	{
		float3 result = 0.0;
		float remaining = 1.0;
		float3 biased = position + normal * NormalBias + view * ViewBias;
		[loop] for (uint cascade = 0; cascade < CascadeCount; cascade++)
		{
			float fade = CascadeFade(cascade, biased);
			float3 irradiance;
			if (fade > 0.0 && SampleCascade(cascade, position, biased, normal, irradiance)) {
				result += remaining * fade * irradiance;
				remaining *= 1.0 - fade;
			}
			if (remaining < 1e-3)
				break;
		}
		if (remaining >= 1e-3)
			result += remaining * FarAmbient(normal, true);
		return result;
	}
}

#if defined(PROBE_USE)
namespace RTGI
{
	// The frame a probe was last needed, counted from 1 and doubled. Odd: only by the rays of those on the screen
	RWStructuredBuffer<uint> ProbeUseRW : register(PROBE_USE);

	static const uint PROBE_SEEN_FRAMES = 64;  // A probe on the screen counts as such this long after it last was

	bool Seen(uint probe)
	{
		uint use = ProbeUseRW[probe];
		return use && !(use & 1) && Frame - (use >> 1) < PROBE_SEEN_FRAMES;
	}

	// Marks the probes GatherIrradiance goes to for a surface
	void MarkProbes(float3 surface, float3 normal, float3 view, bool onScreen)
	{
		float3 position = surface + normal * NormalBias + view * ViewBias;
		float remaining = 1.0;
		[loop] for (uint cascade = 0; cascade < CascadeCount && remaining > 1e-3; cascade++)
		{
			float fade = CascadeFade(cascade, position);
			if (fade <= 0.0)
				continue;
			int3 base = CascadeBase[cascade].xyz;
			int3 corner = clamp(int3(floor(position / CascadeOrigin[cascade].w)) - base, 0, ProbeCounts.xyz - 2);
			bool usable = false;
			[loop] for (uint i = 0; i < 8; i++)
			{
				uint probe = ProbeIndex(cascade, RingPlace(base + corner + int3(i & 1, (i >> 1) & 1, i >> 2)));
				usable = usable || Usable(ProbeInfo[probe]);
				if (onScreen || !Seen(probe))
					ProbeUseRW[probe] = Frame << 1 | (onScreen ? 0 : 1);
			}
			// Where none can answer, the next cascade does
			remaining *= usable ? 1.0 - fade : 1.0;
		}
	}
}
#endif

#endif  // __RTGI_GATHER_HLSLI__
