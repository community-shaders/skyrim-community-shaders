#include "RTGI/SplitSky.hlsli"

StructuredBuffer<uint2> TraceList : register(t0);
StructuredBuffer<uint2> Rays : register(t1);
StructuredBuffer<uint2> PreviousRays : register(t2);
StructuredBuffer<uint> ProbeInfo : register(t3);
RWTexture2D<float4> RadianceRW : register(u0);  // Radiance without the sky's, and in w the sky's visibility
RWTexture2D<float4> RadianceSumRW : register(u1);
RWTexture2D<float> WeightSumRW : register(u2);  // Sums stay around 1, well within a half float

namespace RTGI
{
	static const uint THREADS = 256;  // Fewer than texels: groups mostly wait for memory, and small groups let more of them run at once
	static const uint TILE = 4;       // Side in texels
	static const uint TILES_ACROSS = RADIANCE_TILE / TILE;
	static const uint TILES = TILES_ACROSS * TILES_ACROSS;
	static const uint RAY_WORDS = RAYS_PER_PROBE / 32;
}

// Half floats hold these values exactly, and less groupshared memory lets more groups run at once
groupshared uint2 GroupEdge[4 * RTGI::RADIANCE_TEXELS];
groupshared uint2 GroupLight[RTGI::RAYS_PER_PROBE];
groupshared float4 GroupTowards[RTGI::RAYS_PER_PROBE];                         // w: 1 for a new ray, -1 for one it replaces, 0 for none
groupshared uint GroupNear[RTGI::RAY_WORDS * RTGI::TILES];                     // Per tile of texels, one bit per ray that may reach it
groupshared uint GroupReached[RTGI::RADIANCE_TEXELS * RTGI::RADIANCE_TEXELS];  // Texels to update, x | y << 16
groupshared uint GroupReachedCount;
groupshared uint GroupMore;  // Set if a new probe's missing rays are being filled in

// The lobes are narrow, so a ray only changes a few texels. The others are skipped, as reading and writing them would be
// most of the cost
namespace RTGI
{
	static const float LEAST_WEIGHT = 1e-3;  // Rays below this are ignored
	static const float LEAST_POWER = log(LEAST_WEIGHT);
	static const float REACH = -LEAST_POWER / (2.0 * RADIANCE_SHARPNESS);  // Share of the texels a ray reaches

	static const float NEAR_TILE = 0.786;  // Cosine of a ray's reach (14.1 degrees) plus a tile's radius (23.9 degrees)

	static const float WIDE = 1.0 / 16.0;  // Sharpness of the wide lobe that fills a new probe's gaps, relative to RADIANCE_SHARPNESS

	static const uint RECOUNT = 64;  // Mean updates between two full recounts of a probe's sums, which remove accumulated rounding errors

	uint2 PackHalf(float4 v)
	{
		uint4 h = f32tof16(v);
		return h.xz | h.yw << 16;
	}

	float3 TexelDirection(float2 inner)
	{
		return OctDecode((inner + 0.5) / float(RADIANCE_TEXELS) * 2.0 - 1.0);
	}

	float Power(float3 texelDirection, float3 rayDirection)
	{
		return RADIANCE_SHARPNESS * (dot(texelDirection, rayDirection) - 1.0);
	}

	uint NearPlace(uint2 local, uint word)
	{
		return word * TILES + local.y / TILE * TILES_ACROSS + local.x / TILE;
	}

	void Blend(uint entry, uint thread)
	{
		uint item = TraceList[entry].x, cycle = TraceList[entry].y;
		uint probe = item & 0xFFFFFF, slice = item >> 24;
		bool full = entry < FullCount;
		uint2 corner = ProbeTile(probe) * RADIANCE_TILE;

		// Rebuilds the sums from all stored rays instead of updating them
		bool rebuild = full || Hash(probe ^ Hash(cycle * SLICE_STRIDE + slice)) % RECOUNT == 0;
		uint count = rebuild && !full ? RAYS_PER_PROBE : EntryRayCount(entry), rays = rebuild ? count : 2 * count;
		if (thread == 0) {
			GroupMore = 0;
			GroupReachedCount = 0;
		}
		GroupMemoryBarrierWithGroupSync();
		[loop] for (uint index = thread; index < rays; index += THREADS)
		{
			bool old = index >= count;
			uint ray = rebuild && !full ? index : EntryRay(entry, slice, old ? index - count : index);
			bool before = old || (!full && ray % SLICE_STRIDE > slice);  // Traced in the previous cycle
			float4 light = UnpackRay(old ? PreviousRays[(entry - FullCount) * SLICE_RAYS + index - count] : Rays[probe * RAYS_PER_PROBE + ray]);
			GroupLight[index] = PackHalf(light.w > 0.0 ? SplitSky(light) : 0.0);
			GroupTowards[index] = float4(RayDirection(ray, CycleRotation(before ? cycle - 1 : cycle)), light.w != 0.0 ? (old ? -1.0 : 1.0) : 0.0);
			if (old && light.w == 0.0)
				InterlockedOr(GroupMore, 1);
		}
		GroupMemoryBarrierWithGroupSync();

		uint words = (rays + 31) / 32;
		[loop] for (uint part = thread; part < words * TILES; part += THREADS)
		{
			uint tile = part % TILES, first = part / TILES * 32, near = 0;
			float3 middle = TexelDirection(float2(tile % TILES_ACROSS, tile / TILES_ACROSS) * float(TILE) + 0.5 * float(TILE) - 1.5);
			[loop] for (uint i = first; i < min(first + 32, rays); i++)
				near |= dot(middle, GroupTowards[i].xyz) > NEAR_TILE ? 1u << (i - first) : 0;
			GroupNear[part] = near;
		}
		GroupMemoryBarrierWithGroupSync();

		// Collects the texels to update, to share them evenly among the threads
		[loop] for (uint i = thread; i < RADIANCE_TEXELS * RADIANCE_TEXELS; i += THREADS)
		{
			uint2 inner = uint2(i % RADIANCE_TEXELS, i / RADIANCE_TEXELS), place = inner + 1;
			bool reached = rebuild;
			[branch] if (!rebuild)
			{
				float3 texelDirection = TexelDirection(float2(inner));
				uint near = GroupNear[NearPlace(place, 0)];  // A slice has at most 32 rays, so one word
				[loop] while (near && !reached)
				{
					reached = Power(texelDirection, GroupTowards[firstbitlow(near)].xyz) > LEAST_POWER;
					near &= near - 1;
				}
			}
			if (reached) {
				uint slot;
				InterlockedAdd(GroupReachedCount, 1, slot);
				GroupReached[slot] = place.x | place.y << 16;
			} else if (OnEdge(place, RADIANCE_TEXELS)) {
				GroupEdge[EdgePlace(place, RADIANCE_TEXELS)] = PackHalf(-1.0);  // Unchanged
			}
		}
		GroupMemoryBarrierWithGroupSync();

		[loop] for (uint listed = thread; listed < GroupReachedCount; listed += THREADS)
		{
			uint2 place = uint2(GroupReached[listed] & 0xFFFF, GroupReached[listed] >> 16), texel = corner + place;
			float3 texelDirection = TexelDirection(float2(place) - 1.0);
			float4 change = 0.0;
			float weightChange = 0.0;
			float4 wide = 0.0;
			float wideWeight = 0.0;
			[branch] if (full)
			{
				[loop] for (uint j = 0; j < rays; j++)
				{
					float weight = GroupTowards[j].w * exp(WIDE * Power(texelDirection, GroupTowards[j].xyz));
					wide += weight * UnpackRay(GroupLight[j]);
					wideWeight += weight;
				}
			}
			[loop] for (uint word = 0; word < words; word++)
			{
				uint near = GroupNear[NearPlace(place, word)];
				[loop] while (near)
				{
					uint j = word * 32 + firstbitlow(near);
					near &= near - 1;
					float power = Power(texelDirection, GroupTowards[j].xyz);
					[branch] if (power > LEAST_POWER)
					{
						float weight = GroupTowards[j].w * exp(power);
						change += weight * UnpackRay(GroupLight[j]);
						weightChange += weight;
					}
				}
			}
			float4 sum = max((rebuild ? 0.0 : RadianceSumRW[texel]) + change, 0.0);
			float weights = max((rebuild ? 0.0 : WeightSumRW[texel]) + weightChange, 0.0);
			RadianceSumRW[texel] = StoreHalf(sum, texel.yx, uint2(item, cycle));
			WeightSumRW[texel] = StoreHalf(weights, texel.yx + 77, uint2(item, cycle)).x;
			// Texels without any ray keep their value. A new probe fills them from the wide lobe
			bool seen = weights > 1e-4;
			float4 radiance = seen ? sum / weights : wide / max(wideWeight, 1e-30);
			// A slice only reaches a texel now and then, so the blend covers all updates since the last time
			if (!full && (GroupMore == 0 || !seen))
				radiance = lerp(radiance, RadianceRW[texel], seen ? pow(saturate(ProbeHysteresis(ProbeInfo[probe])), rebuild ? 1.0 : 1.0 / (1.0 - exp(-REACH * float(rays)))) : 1.0);
			radiance = StoreHalf(radiance, texel, uint2(item, cycle));
			RadianceRW[texel] = radiance;
			if (OnEdge(place, RADIANCE_TEXELS))
				GroupEdge[EdgePlace(place, RADIANCE_TEXELS)] = PackHalf(radiance);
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
