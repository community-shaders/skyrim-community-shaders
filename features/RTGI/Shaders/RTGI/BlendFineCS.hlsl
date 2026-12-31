#include "Common/Color.hlsli"
#include "RTGI/Fine.hlsli"

StructuredBuffer<uint> TraceList : register(t0);
StructuredBuffer<uint2> Rays : register(t1);
StructuredBuffer<uint> ProbeInfo : register(t2);
StructuredBuffer<uint2> ShownRays : register(t4);  // x: light of the rays for reflections, see ResolveRaysCS.hlsl
Texture2D<float3> RadianceAtlas : register(t18);
Texture2D<unorm float2> ReachAtlas : register(t22);
// The same contents as the maps of BlendRadianceCS
RWTexture2D<float3> FineRadianceRW : register(u0);
RWTexture2D<unorm float2> FineReachRW : register(u1);
RWStructuredBuffer<uint> FineCountsRW : register(u2);  // See AssignFineCS.hlsl
RWStructuredBuffer<uint4> HarmonicsRW : register(u3);  // As ProbeHarmonics in Fine.hlsli

namespace RTGI
{
	static const uint THREADS = 256;
	static const uint BIN = 4;     // Texels per side. The lobe of a texel ends within the bins around its own
	static const uint BINS = 256;  // Of the largest map
	static const uint ROWS = 16;
	static const uint REGIONS = 16;             // Directions, spread evenly, around which the change of the light is told apart
	static const float REGION_SHARPNESS = 6.0;  // Cosine power of their lobes, which overlap
}

groupshared float3 GroupTowards[RTGI::RAYS_PER_PROBE];
groupshared float4 GroupRays[RTGI::RAYS_PER_PROBE];
groupshared uint GroupFirst[RTGI::BINS];              // The rays of each bin are linked. The first one + 1, or 0
groupshared uint GroupNext[RTGI::RAYS_PER_PROBE];     // The next in the same bin + 1, or 0
groupshared float2 GroupLight[RTGI::RAYS_PER_PROBE];  // Luminance of a ray, and of the stored light in its direction
groupshared float3 GroupSums[RTGI::ROWS];             // Of both over a row of rays, and of the squares of their differences
groupshared float GroupBrighter[RTGI::REGIONS];       // See Brighter

namespace RTGI
{
	// How many updates the stored light counts as. If all rays together are much brighter or darker than it, and by more than the
	// differences of single rays explain, the light has changed
	float Remembered(uint count, out float changed, out float2 total)
	{
		static const float FIRST = 3.0;                                                 // What a new map takes from the coarse one
		static const float UNCHANGED = 0.1, CHANGE = 0.3, CHANCE = 4.0, CERTAIN = 8.0;  // The last two in standard deviations
		float3 sums = 0.0;
		[loop] for (uint i = 0; i < ROWS; i++)
			sums += GroupSums[i];
		total = sums.xy;
		float difference = abs(sums.x - sums.y);
		changed = count > 8 ? smoothstep(UNCHANGED, CHANGE, difference / max(max(sums.x, sums.y), 1e-6)) * smoothstep(CHANCE, CERTAIN, difference / sqrt(max(sums.z, 1e-12))) : 0.0;
		return lerp(min(float(count) + FIRST, float(FINE_TURNS)), FIRST, changed);
	}

	float3 RegionDirection(uint region)
	{
		float height = 1.0 - (2.0 * float(region) + 1.0) / float(REGIONS), across = sqrt(1.0 - height * height), angle = float(region) * 2.39996323;
		return float3(cos(angle) * across, sin(angle) * across, height);
	}

	// How much brighter the rays around a direction are than the stored light. Most texels have no ray nearby in an update. If the light has
	// changed, they follow this. As a region has few rays, all others count a little. total: the sums over them
	float Brighter(float3 direction, float2 total)
	{
		static const float OTHERS = 0.04, MOST = 16.0, DARKEST = 1e-6;
		float2 sums = OTHERS * total + DARKEST;
		[loop] for (uint i = 0; i < RAYS_PER_PROBE; i++)
			sums += exp((dot(direction, GroupTowards[i]) - 1.0) * REGION_SHARPNESS) * GroupLight[i];
		return clamp(sums.x / sums.y, 1.0 / MOST, MOST);
	}

	float BrighterToward(float3 direction)
	{
		float2 sums = 0.0;
		[loop] for (uint i = 0; i < REGIONS; i++)
			sums += exp((dot(direction, RegionDirection(i)) - 1.0) * REGION_SHARPNESS) * float2(GroupBrighter[i], 1.0);
		return sums.x / sums.y;
	}

	void Blend(uint entry, uint thread)
	{
		uint listed = TraceList[entry], probe = ListedProbe(listed), state = HarmonicsRW[FINE_STATES + probe].x, count = state >> FINE_COUNT_SHIFT, texels;
		bool used = (listed & LISTED_FINE) && entry < MOST_RAYS / RAYS_PER_PROBE && (state & FINE_SLOT) && !(ProbeInfo[probe] & PROBE_INACTIVE);
		uint2 corner = FineCorner(state, texels);
		uint bins = texels / BIN;
		GroupFirst[thread] = 0;
		GroupMemoryBarrierWithGroupSync();
		[branch] if (used)
		{
			float3 toward = FineDirection(thread, probe, count);
			float4 light = float4(UnpackRadiance(ShownRays[entry * RAYS_PER_PROBE + thread].x), UnpackRay(Rays[entry * RAYS_PER_PROBE + thread]).w);
			uint2 nearest = min(uint2((OctEncode(toward) * 0.5 + 0.5) * float(texels)), texels - 1), bin = nearest / BIN;
			GroupTowards[thread] = toward;
			GroupRays[thread] = float4(StoredLight(light), light.w);
			InterlockedExchange(GroupFirst[bin.y * bins + bin.x], thread + 1, GroupNext[thread]);
			GroupLight[thread] = float2(Color::RGBToLuminance(GroupRays[thread].rgb), Color::RGBToLuminance(FineRadianceRW[corner + nearest + 1]));
		}
		GroupMemoryBarrierWithGroupSync();
		[branch] if (used && thread < ROWS)
		{
			float3 sums = 0.0;
			[loop] for (uint i = 0; i < RAYS_PER_PROBE / ROWS; i++)
			{
				float2 light = GroupLight[thread * (RAYS_PER_PROBE / ROWS) + i];
				sums += float3(light, (light.x - light.y) * (light.x - light.y));
			}
			GroupSums[thread] = sums;
		}
		GroupMemoryBarrierWithGroupSync();
		float changed;
		float2 total;
		float remembered = Remembered(count, changed, total);
		[branch] if (used && changed > 0.0 && thread < REGIONS)
			GroupBrighter[thread] = Brighter(RegionDirection(thread), total);
		GroupMemoryBarrierWithGroupSync();
		if (!used)
			return;

		bool sky = HasSky();
		uint tile = texels + 2;
		float sharpness = RADIANCE_SHARPNESS * float(texels * texels);
		if (thread == 0 && changed > 0.0)
			InterlockedAdd(FineCountsRW[(Turn & 1) * 128 + 12], 1);  // Mirrors CHANGED in AssignFineCS.hlsl
		[branch] if (thread == 0)
		{
			// After a change the next updates come as soon as those of a new map, but it stays in use
			static const uint FEW = 8;  // Mirrors FIRST in AssignFineCS.hlsl
			uint updates = changed > 0.5 ? FEW : (count + 1 < 2 * FINE_TURNS ? count + 1 : FINE_TURNS);
			HarmonicsRW[FINE_STATES + probe] = uint4((state & 0xFFFF) | updates << FINE_COUNT_SHIFT, 0, 0, 0);
		}
		// So that the weights of an update are 1 on average
		float scale = 2.0 * sharpness / float(RAYS_PER_PROBE);
		[loop] for (uint place = thread; place < tile * tile; place += THREADS)
		{
			uint2 local = uint2(place % tile, place / tile), texel = corner + local, inner;
			float3 direction = TexelDirection(local, texels, inner), radiance = 0.0;
			float weights = 0.0;
			float2 reach = 0.0;
			int2 middle = int2(inner / BIN);
			[loop] for (uint side = 0; side < 9; side++)
			{
				// Beyond the edge of the map, it goes on elsewhere along the edges. Near the middle of an edge that can be a bin beside this one
				int2 beside = middle + int2(side % 3, side / 3) - 1, bin = int2(BorderSource(beside + 1, int(bins))) - 1;
				if (any(beside != bin) && all(abs(bin - middle) <= 1))
					continue;
				[loop] for (uint ray = GroupFirst[bin.y * bins + bin.x]; ray; ray = GroupNext[ray - 1])
				{
					float4 light = GroupRays[ray - 1];
					float weight = scale * exp((dot(direction, GroupTowards[ray - 1]) - 1.0) * sharpness);
					radiance += weight * light.rgb;
					reach += weight * float2(sky && Missed(light.w) ? 1.0 : 0.0, EncodeReach(abs(light.w)));
					weights += weight;
				}
			}
			float3 before;
			float2 reachBefore;
			[branch] if (count)
			{
				before = FineRadianceRW[texel];
				reachBefore = FineReachRW[texel];
				[branch] if (changed > 0.0)
					before *= lerp(1.0, BrighterToward(direction), changed);
			}
			else
			{
				float2 uv = AtlasUV(ProbeTile(probe), RADIANCE_TILE, RADIANCE_TEXELS, direction);
				before = RadianceAtlas.SampleLevel(LinearClampSampler, uv, 0);
				reachBefore = ReachAtlas.SampleLevel(LinearClampSampler, uv, 0);
			}
			float whole = remembered + weights;
			FineRadianceRW[texel] = StoreSmallFloat((before * remembered + radiance) / whole, corner + inner);
			FineReachRW[texel] = StoreUnorm8((reachBefore * remembered + reach) / whole, corner + inner);
		}
	}
}

// Adds the light of a probe's turned rays to its sharp map
[numthreads(RTGI::THREADS, 1, 1)] void main(uint3 groupID : SV_GroupID, uint thread : SV_GroupIndex) {
	RTGI::Blend(groupID.x, thread);
}
