#ifndef __RTGI_GATHER_HLSLI__
#define __RTGI_GATHER_HLSLI__

#include "RTGI/Common.hlsli"
#include "RTGI/Far.hlsli"

// Directions that GatherDirections gathers at once
#if !defined(GATHER_DIRECTIONS)
#	define GATHER_DIRECTIONS 1
#endif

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
	StructuredBuffer<float4> ProbeData : register(t8);  // xyz: offset from the grid point, w: relocation state
#endif

	// Whether a probe has valid light: traced, active and not inside geometry
	bool Usable(uint info)
	{
		return (info & PROBE_TRACED) && !(info & PROBE_INACTIVE) && (info & PROBE_BACKFACES) <= FIXED_RAYS / 4;
	}

	// 1 without back faces, falling to 0 at the limit of Usable. Probes in a hollow, as under a ramp of planks, see some
	// back faces, and their darkness would leak through the surface above
	float Openness(uint info)
	{
		float open = 1.0 - float(info & PROBE_BACKFACES) * 4.0 / float(FIXED_RAYS);
		return max(open * open, 1e-3);
	}

	// Weight of a probe for a surface, without the trilinear part
	float ProbeWeight(uint info, uint2 tile, float3 probePosition, float3 surface, float3 position, float3 normal)
	{
		// Probes behind the surface count less. Measured from the surface, not from the biased position
		float3 fromSurface = probePosition - surface;
		float facing = (dot(fromSurface, normal) / max(length(fromSurface), 1e-2) + 1.0) * 0.5;
		float weight = (facing * facing + 0.2) * Openness(info);

		// Visibility by Chebyshev's inequality from the mean distance and its square. It never reaches 0, so that points no
		// probe sees still get light
		float3 toProbe = (probePosition - position) / Spacing;
		float range = max(length(toProbe), 1e-4);
		float2 moments = DistanceAtlas.SampleLevel(LinearClampSampler, AtlasUV(tile, DISTANCE_TILE, DISTANCE_TEXELS, -toProbe / range), 0);
		if (range > moments.x) {
			float variance = abs(moments.y - moments.x * moments.x);
			float beyond = range - moments.x;
			float bound = variance / max(variance + beyond * beyond, 1e-8);
			weight *= max(bound * bound * bound, 0.05);
		}

		// Small weights fall off faster, which reduces faint leaks
		static const float CRUSH = 0.2;
		if (weight < CRUSH)
			weight *= weight * weight / (CRUSH * CRUSH);
		return weight;
	}

	// Trilinear weight, never quite 0
	float CornerWeight(float3 alpha, int3 offset)
	{
		float3 trilinear = max(lerp(1.0 - alpha, alpha, float3(offset)), 0.001);
		return trilinear.x * trilinear.y * trilinear.z;
	}

	// Weight of the grid at a position: fades out towards the edge of its window
	float GridFade(float3 position)
	{
		static const float WIDTH = 4.0;  // Cells
		float3 grid = position / Spacing - float3(GridBase);
		float3 edges = min(grid, float3(GRID_COUNTS - 1) - grid);
		return saturate(min(edges.x, min(edges.y, edges.z)) / WIDTH);
	}

	// Tracks how much of a cell's weight comes from probes with light. New probes fade in and missing ones count as
	// unknown. Probes inside geometry or in mid-air are left out, and the others take over their share
	struct Knowledge
	{
		float known, whole;

		// Adds a corner and returns its weight, or 0 without usable light
		float Add(uint info, float corner)
		{
			if ((info & PROBE_TRACED) && !Usable(info))
				return 0.0;
			float faded = float(info >> PROBE_FADE_SHIFT & PROBE_FADE) / float(PROBE_FADE);
			whole += corner;
			known += corner * faded;
			return corner * faded;
		}

		float Share()
		{
			return known / max(whole, 1e-6);
		}
	};

	// Square root of the light of a probe at a distance from it
	float3 ProbeIrradiance(uint2 tile, float3 direction, float3 away)
	{
		float3 root = IrradianceRoot(IrradianceAtlas.SampleLevel(LinearClampSampler, IrradianceUV(tile, direction, false), 0).rgb);
		return root * sqrt(GradientScale(IrradianceAtlas.SampleLevel(LinearClampSampler, IrradianceUV(tile, direction, true), 0).rgb, away));
	}

	struct Gathered
	{
		float3 light[GATHER_DIRECTIONS];
	};

	// Cosine weighted mean radiance over the hemisphere around each direction, from the eight probes around a surface and,
	// for the share that they do not know, from the ambient light. The directions share the probes' weights, which cost more
	// than the light. onScreen: false for ray hits, whose light comes back to the probes. They leave out what would grow with
	// every round: an environment term of image based lighting that is made from the probes, and the gradients, whose errors
	// add light on average. added: the share of the ambient light that the caller adds, which is not filled in a second time
	Gathered GatherDirections(float3 surface, float3 normal, float3 view, float3 towards[GATHER_DIRECTIONS], bool onScreen, float added)
	{
		float3 position = surface + normal * NormalBias + view * ViewBias;
		Gathered result = (Gathered)0;
		uint d;
		float share = GridFade(position);
		[branch] if (share > 0.0)
		{
			float3 alpha;
			int3 corner = GridCorner(position, alpha);
			float weightSum = 0.0;
			Knowledge cell = (Knowledge)0;
			[loop] for (uint i = 0; i < 8; i++)
			{
				int3 offset = CellCorner(i), coord = corner + offset;
				uint probe = FindProbe(coord), info = ProbeInfo[probe];
				float weight = cell.Add(info, CornerWeight(alpha, offset));
				if (weight <= 0.0)
					continue;
				uint2 tile = ProbeTile(probe);
				float3 probePosition = float3(coord) * Spacing + ProbeData[probe].xyz;
				weight *= ProbeWeight(info, tile, probePosition, surface, position, normal);
				float3 away = onScreen ? surface - probePosition : 0.0;
				[unroll] for (d = 0; d < GATHER_DIRECTIONS; d++)
				{
					result.light[d] += weight * ProbeIrradiance(tile, towards[d], away);
				}
				weightSum += weight;
			}
			share *= weightSum > 0.0 ? cell.Share() : 0.0;
			[unroll] for (d = 0; d < GATHER_DIRECTIONS; d++)
			{
				float3 mean = result.light[d] / max(weightSum, 1e-30);
				result.light[d] = share * mean * mean;
			}
		}
		float beyond = 1.0 - share - added;
		[branch] if (beyond > 0.001)
		{
			[unroll] for (d = 0; d < GATHER_DIRECTIONS; d++)
			{
				result.light[d] += beyond * FarAmbient(towards[d], onScreen);
			}
		}
		return result;
	}

	// The same for one direction
	float3 GatherTowards(float3 surface, float3 normal, float3 view, float3 towards, bool onScreen, float added)
	{
		float3 directions[GATHER_DIRECTIONS];
		[unroll] for (uint d = 0; d < GATHER_DIRECTIONS; d++)
		{
			directions[d] = towards;
		}
		return GatherDirections(surface, normal, view, directions, onScreen, added).light[0];
	}

	float3 GatherIrradiance(float3 position, float3 normal, float3 view, bool onScreen, float added)
	{
		return GatherTowards(position, normal, view, normal, onScreen, added);
	}
}

// Shaders that mark or request probes define the slots of PROBE_USE, PROBE_REQUESTS, PROBE_REQUEST_COUNT and PROBE_TABLE
#if defined(PROBE_REQUESTS)
namespace RTGI
{
	RWStructuredBuffer<uint> RequestsRW : register(PROBE_REQUESTS);  // Table indices of points without a probe
	RWBuffer<uint> RequestCountRW : register(PROBE_REQUEST_COUNT);   // Dispatch arguments of PlaceProbesCS, and the number of requests in [3]

	// Requests a probe for a grid point. The table entry changes with the first request, which leaves out all others. Only
	// the screen's request may follow one of a ray
	void Request(uint place, bool byRay)
	{
		// Rays leave half of the list to the screen
		if (byRay && RequestCountRW[3] >= MAX_REQUESTS / 2)
			return;
		uint kind = byRay ? REQUESTED_BY_RAY : REQUESTED, before, listed;
		InterlockedMax(ProbeTable[place], kind, before);
		if (before >= kind)
			return;
		InterlockedAdd(RequestCountRW[3], 1, listed);
		[branch] if (listed < MAX_REQUESTS)
		{
			static const uint PLACE_GROUP = 64;  // Mirrors PlaceProbesCS.hlsl
			RequestsRW[listed] = place | (byRay ? RAY_REQUEST : 0);
			InterlockedMax(RequestCountRW[0], listed / PLACE_GROUP + 1);
		}
		else ProbeTable[place] = before;
	}
}
#endif

#if defined(PROBE_USE)
namespace RTGI
{
	// Frame a probe was last used << 1, with bit 0 set if only rays of visible probes used it
	RWStructuredBuffer<uint> ProbeUseRW : register(PROBE_USE);

	// Whether the screen used a probe in this frame or the last. The rays run before the screen's pass
	bool Seen(uint probe)
	{
		uint use = ProbeUseRW[probe];
		return use && !(use & 1) && Frame - (use >> 1) <= 1;
	}

	// Marks the probes that GatherIrradiance reads for a surface as used, and requests the missing ones
	void MarkProbes(float3 surface, float3 normal, float3 view, bool onScreen)
	{
		float3 position = surface + normal * NormalBias + view * ViewBias, alpha;
		if (GridFade(position) <= 0.0)
			return;
		uint use = Frame << 1 | (onScreen ? 0 : 1);
		int3 corner = GridCorner(position, alpha);
		[loop] for (uint i = 0; i < 8; i++)
		{
			uint place = TablePlace(corner + CellCorner(i)), entry = ProbeTable[place], probe = entry - TABLE_PROBES;
			if (entry < (onScreen ? REQUESTED : REQUESTED_BY_RAY))
				Request(place, !onScreen);
			// Most probes are already marked, which saves the write
			else if (probe < POOL && ProbeUseRW[probe] != use && (onScreen || !Seen(probe)))
				ProbeUseRW[probe] = use;
		}
	}
}
#endif

#endif  // __RTGI_GATHER_HLSLI__
