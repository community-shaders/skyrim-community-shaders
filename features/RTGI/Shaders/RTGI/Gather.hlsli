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
		return (info & PROBE_TRACED) && !(info & PROBE_INACTIVE) && (info & PROBE_BACKFACES) <= RAYS_PER_PROBE / 4;
	}

	// 1 without back faces, falling to 0 at the limit of Usable. Probes in a hollow, as under a ramp of planks, see some
	// back faces, and their darkness would leak through the surface above
	float Openness(uint info)
	{
		float open = 1.0 - float(info & PROBE_BACKFACES) * 4.0 / float(RAYS_PER_PROBE);
		return max(open * open, 1e-3);
	}

	// Weight of a probe for a surface, without the trilinear part
	float ProbeWeight(uint info, uint2 tile, float3 probePosition, float3 surface, float3 position, float3 normal, bool fine)
	{
		// Probes behind the surface count less. Measured from the surface, not from the biased position
		float3 fromSurface = probePosition - surface;
		float facing = (dot(fromSurface, normal) / max(length(fromSurface), 1e-2) + 1.0) * 0.5;
		float weight = (facing * facing + 0.02) * Openness(info);

		// Visibility by Chebyshev's inequality from the mean distance and its square. It never reaches 0, so that points no
		// probe sees still get light
		float3 toProbe = (probePosition - position) / GridSpacing(fine);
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

	// Weight of a grid at a position: fades out towards the edge of its window
	float GridFade(float3 position, bool fine)
	{
		static const float WIDTH = 4.0;  // Cells
		float3 grid = position / GridSpacing(fine) - float3(GridStart(fine));
		float3 edges = min(grid, float3(GridSize(fine) - 1) - grid);
		return saturate(min(edges.x, min(edges.y, edges.z)) / WIDTH);
	}

	// Tracks how much of a cell's weight comes from probes with light. New probes fade in and missing ones count as
	// unknown. Resting points and probes inside geometry are left out, and the others take over their share
	struct Knowledge
	{
		float known, whole;

		// Adds a corner and returns its weight, or 0 without usable light
		float Add(uint probe, uint info, float corner)
		{
			if (probe == RESTING_POINT || (info & PROBE_TRACED) && !Usable(info))
				return 0.0;
			float faded = float((info >> PROBE_FADE_SHIFT) & PROBE_FADE) / float(PROBE_FADE);
			whole += corner;
			known += corner * faded;
			return corner * faded;
		}

		float Share()
		{
			return known / max(whole, 1e-6);
		}
	};

	struct Gathered
	{
		float3 light[GATHER_DIRECTIONS];
	};

	// Irradiance / pi from one grid, multiplied by share: how much of the result this grid can provide. The directions
	// share the probes' weights, which cost more than the light
	Gathered GatherGrid(float3 surface, float3 normal, float3 view, float3 towards[GATHER_DIRECTIONS], bool fine, out float share)
	{
		float3 position = surface + normal * NormalBias + view * ViewBias;
		Gathered result = (Gathered)0;
		uint d;
		share = GridFade(position, fine);
		[branch] if (share > 0.0)
		{
			float3 alpha;
			int3 corner = GridCorner(position, fine, alpha);
			Gathered sum = (Gathered)0;
			float weightSum = 0.0;
			Knowledge cell = (Knowledge)0;
			[loop] for (uint i = 0; i < 8; i++)
			{
				int3 offset = CellCorner(i), coord = corner + offset;
				uint probe = FindProbe(coord, fine);
				uint info = ProbeInfo[probe];
				float weight = cell.Add(probe, info, CornerWeight(alpha, offset));
				if (weight <= 0.0)
					continue;
				uint2 tile = ProbeTile(probe);
				weight *= ProbeWeight(info, tile, float3(coord) * GridSpacing(fine) + ProbeData[probe].xyz, surface, position, normal, fine);

				// Blended as square roots
				[unroll] for (d = 0; d < GATHER_DIRECTIONS; d++)
				{
					float3 stored = IrradianceAtlas.SampleLevel(LinearClampSampler, AtlasUV(tile, IRRADIANCE_TILE, IRRADIANCE_TEXELS, towards[d]), 0).rgb;
					sum.light[d] += weight * pow(max(stored, 0.0), IRRADIANCE_GAMMA * 0.5);
				}
				weightSum += weight;
			}
			share *= weightSum > 0.0 ? cell.Share() : 0.0;
			[unroll] for (d = 0; d < GATHER_DIRECTIONS; d++)
			{
				float3 mean = sum.light[d] / max(weightSum, 1e-30);
				result.light[d] = share * mean * mean;
			}
		}
		return result;
	}

	// Cosine weighted mean radiance over the hemisphere around each direction. Uses the fine grid if asked, then the coarse
	// one for the remaining share, then the ambient light. Only ray hits leave out the fine grid. They also leave out the
	// environment term of image based lighting: it comes from the probes, so light could grow with every round. added: the
	// share of the ambient light that the caller adds, which is not filled in a second time
	Gathered GatherDirections(float3 surface, float3 normal, float3 view, float3 towards[GATHER_DIRECTIONS], bool fine, float added)
	{
		float remaining = 1.0, share;
		Gathered result = (Gathered)0;
		if (fine) {
			result = GatherGrid(surface, normal, view, towards, true, share);
			remaining -= share;
		}
		[branch] if (remaining > 0.001)
		{
			Gathered coarse = GatherGrid(surface, normal, view, towards, false, share);
			float beyond = remaining * (1.0 - share) - added;
			[unroll] for (uint d = 0; d < GATHER_DIRECTIONS; d++)
			{
				result.light[d] += remaining * coarse.light[d];
				if (beyond > 0.001)
					result.light[d] += beyond * FarAmbient(towards[d], fine);
			}
		}
		return result;
	}

	// The same for one direction
	float3 GatherTowards(float3 surface, float3 normal, float3 view, float3 towards, bool fine, float added)
	{
		float3 directions[GATHER_DIRECTIONS];
		[unroll] for (uint d = 0; d < GATHER_DIRECTIONS; d++)
		{
			directions[d] = towards;
		}
		return GatherDirections(surface, normal, view, directions, fine, added).light[0];
	}

	float3 GatherIrradiance(float3 position, float3 normal, float3 view, bool fine, float added)
	{
		return GatherTowards(position, normal, view, normal, fine, added);
	}
}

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

	// Requests for missing probes: the counters of the screen and the rays, their two lists of table indices, and a hash
	// table that filters most repeats
	RWStructuredBuffer<uint> RequestsRW : register(PROBE_REQUESTS);

	void Request(uint place, bool onScreen)
	{
		static const uint ASKED_BY_SCREEN = 0x80000000;
		uint asked = place | (Frame & 0x7F) << 24 | ASKED_BY_SCREEN, slot = FILTER_START + Hash(place) % FILTER;
		uint either = onScreen ? 0 : ASKED_BY_SCREEN;  // A ray also skips what the screen asked for
		if ((RequestsRW[slot] | either) == asked)
			return;
		// Threads that read the slot at the same time all get here, but only one of them finds it unchanged
		uint before;
		InterlockedExchange(RequestsRW[slot], onScreen ? asked : asked & ~ASKED_BY_SCREEN, before);
		if ((before | either) == asked)
			return;
		uint list = onScreen ? 0 : 1, listed;
		InterlockedAdd(RequestsRW[list], 1, listed);
		if (listed < MAX_REQUESTS)
			RequestsRW[REQUESTS_START + list * MAX_REQUESTS + listed] = place;
	}

	// Marks a grid's probes around a surface as used, and requests the missing ones
	void MarkGrid(float3 surface, float3 normal, float3 view, bool onScreen, bool fine)
	{
		float3 position = surface + normal * NormalBias + view * ViewBias, alpha;
		if (GridFade(position, fine) <= 0.0)
			return;
		uint use = Frame << 1 | (onScreen ? 0 : 1);
		int3 corner = GridCorner(position, fine, alpha);
		[loop] for (uint i = 0; i < 8; i++)
		{
			int3 coord = corner + CellCorner(i);
			uint probe = FindProbe(coord, fine);
			// Skips the write if already marked, which is the common case
			if (probe == NO_PROBE)
				Request(RingPlace(coord, fine), onScreen);
			else if (probe != RESTING_POINT && ProbeUseRW[probe] != use && (onScreen || !Seen(probe)))
				ProbeUseRW[probe] = use;
		}
	}

	// Marks the probes GatherIrradiance reads for a surface. Ray hits only use the coarse grid; the screen uses both, as
	// the coarse one fills in where the fine one has no light yet
	void MarkProbes(float3 surface, float3 normal, float3 view, bool onScreen)
	{
		if (onScreen)
			MarkGrid(surface, normal, view, true, true);
		MarkGrid(surface, normal, view, onScreen, false);
	}
}
#endif

#endif  // __RTGI_GATHER_HLSLI__
