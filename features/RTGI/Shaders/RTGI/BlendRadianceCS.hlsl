#include "RTGI/SplitSky.hlsli"
#include "RTGI/TexelRays.hlsli"

StructuredBuffer<uint2> TraceList : register(t0);
StructuredBuffer<uint2> Rays : register(t1);
StructuredBuffer<uint2> PreviousRays : register(t2);
StructuredBuffer<uint> ProbeInfo : register(t3);
StructuredBuffer<RTGI::TexelRays> RayTable : register(t4);
RWTexture2D<float4> RadianceRW : register(u0);  // Radiance without the sky's, and in w the sky's visibility

namespace RTGI
{
	static const uint THREADS = 256;  // Fewer than texels: groups mostly wait for memory, and small groups let more of them run at once

	static const float REACH = -log(LEAST_WEIGHT) / (2.0 * RADIANCE_SHARPNESS);  // Share of the texels a ray reaches

	static const float WIDE_SHARPNESS = RADIANCE_SHARPNESS / 16.0;  // Cosine power of the wide lobe that fills a new probe's gaps
}

groupshared uint2 GroupEdge[4 * RTGI::RADIANCE_TEXELS];  // Half floats hold these values exactly
groupshared float4 GroupLight[RTGI::FIRST_RAYS];         // Only for new probes, like the next
groupshared float3 GroupTowards[RTGI::FIRST_RAYS];
groupshared uint GroupReached[RTGI::RADIANCE_MAP];
groupshared uint GroupReachedCount;
groupshared uint GroupMore;  // Set if a new probe's missing rays are being filled in

// The lobes are narrow, so a slice only changes a few texels. Each of those is summed again from the stored rays that
// reach it. The others are skipped, as reading and writing them would be most of the cost
namespace RTGI
{
	uint2 PackHalf(float4 v)
	{
		uint4 h = f32tof16(v);
		return h.xz | h.yw << 16;
	}

	// Whether a ray of this slice reaches the texel
	bool Reaches(TexelRays packed, uint slice)
	{
		uint3 low = packed & 0xFFFF, high = packed >> 16;
		return any(((low % SLICE_STRIDE == slice) && (low != 0)) || ((high % SLICE_STRIDE == slice) && (high != 0)));
	}

	void AddRay(uint entry, uint probe, inout float4 sum, inout float weights)
	{
		float4 light = UnpackRay(Rays[probe * RAYS_PER_PROBE + (entry & 0xFF)]);
		float weight = light.w != 0.0 ? TexelRayWeight(entry) : 0.0;  // 0: not traced yet
		sum += weight * (light.w > 0.0 ? SplitSky(light) : 0.0);
		weights += weight;
	}

	void Blend(uint entry, uint thread)
	{
		uint item = TraceList[entry].x, cycle = TraceList[entry].y;
		uint probe = item & 0xFFFFFF, slice = item >> 24;
		bool full = entry < FullCount;
		uint2 corner = ProbeTile(probe) * RADIANCE_TILE;

		if (thread == 0) {
			GroupMore = 0;
			GroupReachedCount = 0;
		}
		GroupMemoryBarrierWithGroupSync();
		[branch] if (full)
		{
			if (thread < FIRST_RAYS) {
				uint ray = EntryRay(entry, slice, thread);
				float4 light = UnpackRay(Rays[probe * RAYS_PER_PROBE + ray]);
				GroupLight[thread] = light.w > 0.0 ? SplitSky(light) : 0.0;
				GroupTowards[thread] = RayDirection(ray, CycleRotation(cycle));
			}
		}
		else if (thread < SLICE_RAYS && UnpackRay(PreviousRays[(entry - FullCount) * SLICE_RAYS + thread]).w == 0.0)
		{
			InterlockedOr(GroupMore, 1);
		}

		// Collects the texels to update, to share them evenly among the threads
		[loop] for (uint i = thread; i < RADIANCE_MAP; i += THREADS)
		{
			uint2 place = uint2(i % RADIANCE_TEXELS, i / RADIANCE_TEXELS) + 1;
			if (full || Reaches(RayTable[TexelRaysPlace(cycle, i)], slice) || Reaches(RayTable[TexelRaysPlace(cycle - 1, i)], slice)) {
				uint slot;
				InterlockedAdd(GroupReachedCount, 1, slot);
				GroupReached[slot] = i;
			} else if (OnEdge(place, RADIANCE_TEXELS)) {
				GroupEdge[EdgePlace(place, RADIANCE_TEXELS)] = PackHalf(-1.0);  // Unchanged
			}
		}
		GroupMemoryBarrierWithGroupSync();

		[loop] for (uint listed = thread; listed < GroupReachedCount; listed += THREADS)
		{
			uint place = GroupReached[listed];
			uint2 inner = uint2(place % RADIANCE_TEXELS, place / RADIANCE_TEXELS) + 1, texel = corner + inner;
			float4 sum = 0.0, wide = 0.0;
			float weights = 0.0, wideWeight = 0.0;
			TexelRays current = RayTable[TexelRaysPlace(cycle, place)], before = RayTable[TexelRaysPlace(cycle - 1, place)];
			[unroll] for (uint i = 0; i < TEXEL_RAYS; i++)
			{
				// The rays up to this slice were traced in this cycle, the others in the one before
				uint now = TexelRay(current, i), then = TexelRay(before, i);
				[branch] if (now && (full || now % SLICE_STRIDE <= slice))
					AddRay(now, probe, sum, weights);
				[branch] if (then && !full && then % SLICE_STRIDE > slice)
					AddRay(then, probe, sum, weights);
			}
			// Texels without any ray keep their value. A new probe fills them from the wide lobe
			bool seen = weights > 1e-4;
			[branch] if (full && !seen)
			{
				float3 texelDirection = TexelDirection(place);
				[loop] for (uint j = 0; j < FIRST_RAYS; j++)
				{
					float weight = exp(WIDE_SHARPNESS * (dot(texelDirection, GroupTowards[j]) - 1.0));
					wide += weight * GroupLight[j];
					wideWeight += weight;
				}
			}
			float4 radiance = seen ? sum / weights : wide / max(wideWeight, 1e-30);
			// Only some updates change a texel, so the hysteresis is raised to the average number of updates per change
			if (!full && (GroupMore == 0 || !seen))
				radiance = lerp(radiance, RadianceRW[texel], seen ? pow(saturate(ProbeHysteresis(ProbeInfo[probe])), 1.0 / (1.0 - exp(-REACH * float(2 * SLICE_RAYS)))) : 1.0);
			radiance = StoreHalf(radiance, texel, uint2(item, cycle));
			RadianceRW[texel] = radiance;
			if (OnEdge(inner, RADIANCE_TEXELS))
				GroupEdge[EdgePlace(inner, RADIANCE_TEXELS)] = PackHalf(radiance);
		}
		GroupMemoryBarrierWithGroupSync();
		[loop] for (uint k = thread; k < 4 * (RADIANCE_TILE - 1); k += THREADS)
		{
			uint2 local = BorderTexel(k, RADIANCE_TILE);
			float4 radiance = UnpackRay(GroupEdge[EdgePlace(BorderSource(int2(local), int(RADIANCE_TEXELS)), RADIANCE_TEXELS)]);
			if (radiance.w >= 0.0)
				RadianceRW[corner + local] = radiance;
		}
	}
}

[numthreads(RTGI::THREADS, 1, 1)] void main(uint3 groupID : SV_GroupID, uint thread : SV_GroupIndex) {
	RTGI::Blend(groupID.x, thread);
}
