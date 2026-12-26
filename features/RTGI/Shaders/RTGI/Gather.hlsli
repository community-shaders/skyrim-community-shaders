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

	// How far a probe is from being inside something, up to 1. One in a hollow, as under a ramp of planks, sees only some
	// back faces and could still answer, but its darkness would show through what covers it
	float Openness(uint info)
	{
		float open = 1.0 - float(info & PROBE_BACKFACES) * 4.0 / float(RAYS_PER_PROBE);
		return max(open * open, 1e-3);
	}

	// How much a probe counts for a surface, but for its place in the cell
	float ProbeWeight(uint info, uint2 tile, float3 probePosition, float3 surface, float3 position, float3 normal, bool fine)
	{
		// Facing the probe, from the surface itself rather than the biased point
		float3 fromSurface = probePosition - surface;
		float facing = (dot(fromSurface, normal) / max(length(fromSurface), 1e-2) + 1.0) * 0.5;
		float weight = (facing * facing + 0.02) * Openness(info);

		// Chebyshev's bound on what of the probe's surroundings lies beyond the point. It never quite rules a
		// probe out: where none sees the point, all share it
		float3 toProbe = (probePosition - position) / GridSpacing(fine);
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

	// How much a grid answers for a place: less towards the edge of its window
	float GridFade(float3 position, bool fine)
	{
		static const float WIDTH = 4.0;  // Cells
		float3 grid = position / GridSpacing(fine) - float3(GridStart(fine));
		float3 edges = min(grid, float3(GridSize(fine) - 1) - grid);
		return saturate(min(edges.x, min(edges.y, edges.z)) / WIDTH);
	}

	// How much of a cell its probes know. New ones fade in, and points whose probe is still to come know nothing.
	// Points that rest and probes in something solid never answer, and leave their share to the others
	struct Knowledge
	{
		float known, whole;

		// The weight of a probe that answers, or 0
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

	// What a grid's probes around a surface know of its light, by how much of it they know, which is left in share
	float3 GatherGrid(float3 surface, float3 normal, float3 view, float3 towards, bool fine, out float share)
	{
		float3 position = surface + normal * NormalBias + view * ViewBias;
		float3 result = 0.0;
		share = GridFade(position, fine);
		[branch] if (share > 0.0)
		{
			float3 alpha;
			int3 corner = GridCorner(position, fine, alpha);
			float3 sum = 0.0;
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

				// Probes blend by the square root of their light
				float3 stored = IrradianceAtlas.SampleLevel(LinearClampSampler, AtlasUV(tile, IRRADIANCE_TILE, IRRADIANCE_TEXELS, towards), 0).rgb;
				sum += weight * pow(max(stored, 0.0), IRRADIANCE_GAMMA * 0.5);
				weightSum += weight;
			}
			share *= weightSum > 0.0 ? cell.Share() : 0.0;
			sum /= max(weightSum, 1e-30);
			result = share * sum * sum;
		}
		return result;
	}

	// Mean radiance at a surface over the hemisphere around a direction, cosine weighted: from the fine grid where asked,
	// from the other as far as that does not know, and the rest from the light from beyond
	float3 GatherTowards(float3 surface, float3 normal, float3 view, float3 towards, bool fine)
	{
		float remaining = 1.0, share;
		float3 result = 0.0;
		if (fine) {
			result = GatherGrid(surface, normal, view, towards, true, share);
			remaining -= share;
		}
		[branch] if (remaining > 0.001)
		{
			result += remaining * GatherGrid(surface, normal, view, towards, false, share);
			remaining *= 1.0 - share;
			if (remaining > 0.001)
				result += remaining * FarAmbient(towards, true);
		}
		return result;
	}

	float3 GatherIrradiance(float3 position, float3 normal, float3 view, bool fine)
	{
		return GatherTowards(position, normal, view, normal, fine);
	}
}

#if defined(PROBE_USE)
namespace RTGI
{
	// The frame a probe was last needed, counted from 1 and doubled. Odd: only by the rays of those on the screen
	RWStructuredBuffer<uint> ProbeUseRW : register(PROBE_USE);

	// Whether the screen needed a probe this frame or, as the screen comes after the rays, the last one
	bool Seen(uint probe)
	{
		uint use = ProbeUseRW[probe];
		return use && !(use & 1) && Frame - (use >> 1) <= 1;
	}

	// Points without a probe that something needs: how many the screen and the rays ask for, their places in the ring,
	// and what was asked for lately, so that most are listed once
	RWStructuredBuffer<uint> RequestsRW : register(PROBE_REQUESTS);

	void Request(uint place, bool onScreen)
	{
		static const uint ASKED_BY_SCREEN = 0x80000000;
		uint asked = place | (Frame & 0x7F) << 24, slot = FILTER_START + Hash(place) % FILTER;
		uint before = RequestsRW[slot];
		if (before == (asked | ASKED_BY_SCREEN) || (!onScreen && before == asked))
			return;
		RequestsRW[slot] = asked | (onScreen ? ASKED_BY_SCREEN : 0);
		uint list = onScreen ? 0 : 1, listed;
		InterlockedAdd(RequestsRW[list], 1, listed);
		if (listed < MAX_REQUESTS)
			RequestsRW[REQUESTS_START + list * MAX_REQUESTS + listed] = place;
	}

	// Marks a grid's probes around a surface, and asks for those that are missing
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
			// Most are marked many times a frame
			if (probe == NO_PROBE)
				Request(RingPlace(coord, fine), onScreen);
			else if (probe != RESTING_POINT && ProbeUseRW[probe] != use && (onScreen || !Seen(probe)))
				ProbeUseRW[probe] = use;
		}
	}

	// The probes GatherIrradiance goes to for a surface. What the rays meet makes do with the coarse grid, which on the
	// screen also stands in where the fine one is not there yet
	void MarkProbes(float3 surface, float3 normal, float3 view, bool onScreen)
	{
		if (onScreen)
			MarkGrid(surface, normal, view, true, true);
		MarkGrid(surface, normal, view, onScreen, false);
	}
}
#endif

#endif  // __RTGI_GATHER_HLSLI__
