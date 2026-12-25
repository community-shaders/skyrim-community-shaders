#include "Common/SharedData.hlsli"
#include "RTGI/Common.hlsli"

StructuredBuffer<uint2> TraceList : register(t0);
StructuredBuffer<uint2> Rays : register(t1);
StructuredBuffer<uint2> PreviousRays : register(t2);
StructuredBuffer<uint> ProbeInfo : register(t3);
RWTexture2D<float4> RadianceRW : register(u0);  // Light of what lies there, but for the sky, and the share of the sky in sight
RWTexture2D<float4> RadianceSumRW : register(u1);
RWTexture2D<float> WeightSumRW : register(u2);  // The weights a texel gets add up to about 1 at most: no sum outgrows a half float

namespace RTGI
{
	static const uint THREADS = 256;  // Far fewer than texels: a group waits for its memory most of the time, and small ones leave room for others meanwhile
	static const uint TILE = 4;       // Side in texels
	static const uint TILES_ACROSS = RADIANCE_TILE / TILE;
	static const uint TILES = TILES_ACROSS * TILES_ACROSS;
	static const uint RAY_WORDS = RAYS_PER_PROBE / 32;
}

// As half floats, which hold it all exactly: the less memory a group takes, the more of them run at once
groupshared uint2 GroupEdge[4 * RTGI::RADIANCE_TEXELS];
groupshared uint2 GroupLight[RTGI::RAYS_PER_PROBE];
groupshared float4 GroupTowards[RTGI::RAYS_PER_PROBE];                         // w: 1 a new ray, -1 one it replaces, 0 none
groupshared uint GroupNear[RTGI::RAY_WORDS * RTGI::TILES];                     // For each tile of texels, a bit for every ray that may reach one of them
groupshared uint GroupReached[RTGI::RADIANCE_TEXELS * RTGI::RADIANCE_TEXELS];  // The texels with something to do, x and y
groupshared uint GroupReachedCount;
groupshared uint GroupMore;  // Rays a new probe did not have yet

// A ray reaches only the few texels that look its way. All others are left alone: most of the cost would be in
// reading and writing those
namespace RTGI
{
	static const float LEAST_WEIGHT = 1e-3;  // Of a ray that counts
	static const float LEAST_POWER = log(LEAST_WEIGHT);
	static const float REACH = -LEAST_POWER / (2.0 * RADIANCE_SHARPNESS);  // The share of the texels a ray reaches

	static const float NEAR_TILE = 0.786;  // Cosine of the angle a ray reaches, and that from a tile's middle to its farthest texel: 14.1 and 23.9 degrees

	static const float WIDE = 1.0 / 16.0;  // How sharply a new probe's few rays fill in for those it lacks, as a share

	static const uint RECOUNT = 64;  // Updates of a probe between two that count its sums anew, for what rounding has added up

	uint2 PackHalf(float4 v)
	{
		uint4 h = f32tof16(v);
		return h.xz | h.yw << 16;
	}

	float4 LightAndSky(float4 ray)
	{
		bool sky = ray.w >= 0.99 * MAX_RAY_DISTANCE && !(SharedData::InInterior || SharedData::HideSky);
		return sky ? float4(0.0, 0.0, 0.0, 1.0) : float4(ray.w > 0.0 ? ray.rgb : 0.0, 0.0);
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

		// A slice, and the rays it replaces, are never more than half of all rays
		bool anew = full || Hash(probe ^ Hash(cycle * SliceStride + slice)) % RECOUNT == 0;
		uint count = anew && !full ? RAYS_PER_PROBE : EntryRayCount(entry), rays = anew ? count : 2 * count;
		if (thread == 0) {
			GroupMore = 0;
			GroupReachedCount = 0;
		}
		GroupMemoryBarrierWithGroupSync();
		[loop] for (uint index = thread; index < rays; index += THREADS)
		{
			bool old = index >= count;
			uint ray = anew && !full ? index : EntryRay(entry, slice, old ? index - count : index);
			bool before = old || (!full && ray % SliceStride > slice);  // Of the cycle before this one
			float4 light = UnpackRay(old ? PreviousRays[(entry - FullCount) * SliceRays + index - count] : Rays[probe * RAYS_PER_PROBE + ray]);
			GroupLight[index] = PackHalf(LightAndSky(light));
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

		// Few texels have something to do: those are listed, and shared out among the threads
		[loop] for (uint i = thread; i < RADIANCE_TEXELS * RADIANCE_TEXELS; i += THREADS)
		{
			uint2 inner = uint2(i % RADIANCE_TEXELS, i / RADIANCE_TEXELS), place = inner + 1;
			bool reached = anew;
			[branch] if (!anew)
			{
				float3 texelDirection = TexelDirection(float2(inner));
				uint near = GroupNear[NearPlace(place, 0)];  // Of a slice's rays, which are no more than 32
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
				GroupEdge[EdgePlace(place, RADIANCE_TEXELS)] = PackHalf(-1.0);  // Nothing to store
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
			float4 sum = max((anew ? 0.0 : RadianceSumRW[texel]) + change, 0.0);
			float weights = max((anew ? 0.0 : WeightSumRW[texel]) + weightChange, 0.0);
			RadianceSumRW[texel] = StoreHalf(sum, texel.yx, uint2(item, cycle));
			WeightSumRW[texel] = StoreHalf(weights, texel.yx + 77, uint2(item, cycle)).x;
			// Where no ray looks yet, what was there stays. A new probe has the light from about there
			bool seen = weights > 1e-4;
			float4 radiance = seen ? sum / weights : wide / max(wideWeight, 1e-30);
			// It moves as far as in all the updates since a slice last reached it
			if (!full && (GroupMore == 0 || !seen))
				radiance = lerp(radiance, RadianceRW[texel], seen ? pow(saturate(ProbeHysteresis(ProbeInfo[probe])), anew ? 1.0 : 1.0 / (1.0 - exp(-REACH * float(rays)))) : 1.0);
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
