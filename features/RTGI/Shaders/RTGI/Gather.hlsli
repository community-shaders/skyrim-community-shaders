#ifndef __RTGI_GATHER_HLSLI__
#define __RTGI_GATHER_HLSLI__

#include "RTGI/Common.hlsli"
#include "RTGI/Far.hlsli"
#include "RTGI/FarField.hlsli"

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
	StructuredBuffer<uint> ProbeOffset : register(t53);
#else
	Texture2D<float4> IrradianceAtlas : register(t5);
	Texture2D<float2> DistanceAtlas : register(t6);
	StructuredBuffer<uint> ProbeInfo : register(t7);
	StructuredBuffer<uint> ProbeOffset : register(t8);  // From the grid point, see PackOffset
#endif

	// Whether a probe has valid light: traced, active and not inside geometry
	bool Usable(uint info)
	{
		return (info & PROBE_TRACED) && !(info & PROBE_INACTIVE) && (info & PROBE_BACKFACES) <= PROBE_BACKFACES / 4;
	}

	// 1 without back faces, falling to 0 at the limit of Usable. Probes in a hollow, as under a ramp of planks, see some
	// back faces, and their darkness would leak through the surface above
	float Openness(uint info)
	{
		float open = 1.0 - float(info & PROBE_BACKFACES) * 4.0 / float(PROBE_BACKFACES);
		return max(open * open, 1e-3);
	}

	// Weight of a probe for a surface, without the trilinear part
	float ProbeWeight(uint info, uint2 tile, float3 probePosition, float3 surface, float3 position, float3 normal, float spacing)
	{
		// Probes behind the surface count less. Measured from the surface, not from the biased position
		float3 fromSurface = probePosition - surface;
		float facing = (dot(fromSurface, normal) / max(length(fromSurface), 1e-2) + 1.0) * 0.5;
		float weight = (facing * facing + 0.2) * Openness(info);

		// Visibility by Chebyshev's inequality from the mean distance and its square. It never reaches 0, so that points no
		// probe sees still get light
		float3 toProbe = (probePosition - position) / spacing;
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

	// Tracks how much of a cell's weight comes from probes with light. Missing ones count as unknown. Probes inside geometry or in mid-air are left out, and the others take over their share
	struct Knowledge
	{
		float known, whole;

		// Adds a corner and returns its weight, or 0 without usable light
		float Add(uint info, float corner)
		{
			if ((info & PROBE_TRACED) && !Usable(info))
				return 0.0;
			float usable = info & PROBE_TRACED ? corner : 0.0;
			whole += corner;
			known += usable;
			return usable;
		}

		float Share()
		{
			return known / max(whole, 1e-6);
		}

		// The same on screen, where probes are only missing for a few frames, or if there are too many. Then a quarter of a cell is
		// enough for the whole, as its light is mostly closer to that of the others than what stands in for it
		float ShareOnScreen()
		{
			return saturate(4.0 * Share());
		}

		// What the light around the camera stands in for. Where no probe is of use, as in mid-air below the open sky, none is missing
		float MissingOnScreen()
		{
			return whole > 0.0 ? 1.0 - ShareOnScreen() : 0.0;
		}
	};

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

	// Square root of the light of a probe
	float3 ProbeIrradiance(uint2 tile, float3 direction)
	{
		return IrradianceRoot(IrradianceAtlas.SampleLevel(LinearClampSampler, AtlasUV(tile, IRRADIANCE_TILE, IRRADIANCE_TEXELS, direction), 0).rgb);
	}

	struct Gathered
	{
		float3 light[GATHER_DIRECTIONS];
		float known;    // Share of the light that the probes know
		float missing;  // Share for which there are probes without light yet
	};

	// Cosine weighted mean radiance over the hemisphere around each direction, from the eight probes around a surface, or those
	// of two grids where they meet, times the share that they know. The directions share the probes' weights, which cost more
	// than the light. onScreen: false for ray hits, whose light may come back to the probes. They leave out what would grow
	// with every round: an environment term of image based lighting that is made from the probes
	Gathered GatherKnown(float3 surface, float3 normal, float3 view, float3 towards[GATHER_DIRECTIONS], bool onScreen)
	{
		GridPair grids = FindGrids(surface);
		Gathered result = (Gathered)0;
		uint d;
		[loop] for (uint g = 0; g < grids.count; g++)
		{
			GridCell at = CellOf(grids, g, surface, normal, view);
			if (at.share <= 0.0)
				continue;
			float3 light[GATHER_DIRECTIONS];
			[unroll] for (d = 0; d < GATHER_DIRECTIONS; d++)
			{
				light[d] = 0.0;
			}
			float weightSum = 0.0;
			Knowledge cell = (Knowledge)0;
			[loop] for (uint i = 0; i < 8; i++)
			{
				uint probe;
				float weight = WeighProbe(at, i, surface, normal, cell, probe);
				if (weight <= 0.0)
					continue;
				[unroll] for (d = 0; d < GATHER_DIRECTIONS; d++)
				{
					light[d] += weight * ProbeIrradiance(ProbeTile(probe), towards[d]);
				}
				weightSum += weight;
			}
			float share = weightSum > 0.0 ? at.share * (onScreen ? cell.ShareOnScreen() : cell.Share()) : 0.0;
			[unroll] for (d = 0; d < GATHER_DIRECTIONS; d++)
			{
				float3 mean = light[d] / max(weightSum, 1e-30);
				result.light[d] += share * mean * mean;
			}
			result.known += share;
			result.missing += onScreen ? at.share * cell.MissingOnScreen() : 0.0;
		}
		return result;
	}

	// The same with the light around the camera and the ambient light for what the probes do not know
	Gathered GatherDirections(float3 surface, float3 normal, float3 view, float3 towards[GATHER_DIRECTIONS], bool onScreen)
	{
		Gathered result = GatherKnown(surface, normal, view, towards, onScreen);
		float beyond = 1.0 - result.known - result.missing;
		[branch] if (result.missing > 0.001)
		{
			[unroll] for (uint d = 0; d < GATHER_DIRECTIONS; d++)
			{
				result.light[d] += result.missing * SurroundingLight(towards[d], 1.0);
			}
		}
		[branch] if (beyond > 0.001)
		{
			[unroll] for (uint d = 0; d < GATHER_DIRECTIONS; d++)
			{
				result.light[d] += beyond * FarAmbient(towards[d], onScreen);
			}
		}
		return result;
	}

	// The same for one direction
	float3 GatherTowards(float3 surface, float3 normal, float3 view, float3 towards, bool onScreen)
	{
		float3 directions[GATHER_DIRECTIONS];
		[unroll] for (uint d = 0; d < GATHER_DIRECTIONS; d++)
		{
			directions[d] = towards;
		}
		return GatherDirections(surface, normal, view, directions, onScreen).light[0];
	}

	float3 GatherIrradiance(float3 position, float3 normal, float3 view, bool onScreen)
	{
		return GatherTowards(position, normal, view, normal, onScreen);
	}
}

// Shaders that mark or request probes define the slots of PROBE_USE, PROBE_REQUESTS, PROBE_REQUEST_COUNT and PROBE_TABLE
#if defined(PROBE_REQUESTS)
namespace RTGI
{
	RWStructuredBuffer<uint> RequestsRW : register(PROBE_REQUESTS);  // Table indices of points without a probe
	RWBuffer<uint> RequestCountRW : register(PROBE_REQUEST_COUNT);   // Dispatch arguments of PlaceProbesCS, and the number of requests in [3]

	// Requests a probe for a grid point. The table entry changes with the first request, which leaves out all others
	void Request(uint place)
	{
		uint before, listed;
		InterlockedMax(ProbeTable[place], REQUESTED, before);
		if (before >= REQUESTED)
			return;
		InterlockedAdd(RequestCountRW[3], 1, listed);
		[branch] if (listed < MAX_REQUESTS)
		{
			static const uint PLACE_GROUP = 64;  // Mirrors PlaceProbesCS.hlsl
			RequestsRW[listed] = place;
			InterlockedMax(RequestCountRW[0], listed / PLACE_GROUP + 1);
		}
		else ProbeTable[place] = before;
	}
}
#endif

#if defined(PROBE_USE)
namespace RTGI
{
	RWStructuredBuffer<uint> ProbeUseRW : register(PROBE_USE);  // Frame in which the screen last used a probe

	static const uint MARKS = 16;

	// Marks one of up to MARKS probes that GatherIrradiance reads for a surface as used, or requests it if it is missing. Where
	// it changes between two grids, these are the probes of both
	void MarkProbe(float3 surface, float3 normal, float3 view, uint i)
	{
		GridPair grids = FindGrids(surface);
		if (i / 8 >= grids.count)
			return;
		GridCell at = CellAround(surface, normal, view, grids.first + i / 8);
		if (at.share <= 0.0)
			return;
		uint place = TablePlace(at.corner + CellCorner(i & 7), at.grid), entry = ProbeTable[place], probe = entry - TABLE_PROBES;
		if (entry < REQUESTED)
			Request(place);
		// Most probes are already marked, which saves the write
		else if (probe < POOL && ProbeUseRW[probe] != Frame)
			ProbeUseRW[probe] = Frame;
	}
}
#endif

#endif  // __RTGI_GATHER_HLSLI__
