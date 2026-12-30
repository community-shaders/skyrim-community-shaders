#include "Common/Color.hlsli"
#include "RTGI/Common.hlsli"

StructuredBuffer<uint> TraceList : register(t0);
StructuredBuffer<uint2> Rays : register(t1);
StructuredBuffer<uint> ProbeInfo : register(t2);
StructuredBuffer<float> ProbeAge : register(t3);  // Seconds since the last update
// The three levels of the reflection maps: radiance without the sky's, then the visibility of the sky and the distance of
// what is seen, see EncodeReach
RWTexture2D<float3> RadianceRW : register(u0);
RWTexture2D<unorm float2> ReachRW : register(u1);
RWTexture2D<float3> Radiance1RW : register(u2);
RWTexture2D<unorm float2> Reach1RW : register(u3);
RWTexture2D<float3> Radiance2RW : register(u4);
RWTexture2D<unorm float2> Reach2RW : register(u5);

struct Texel
{
	float3 radiance;
	uint reach;  // Two half floats
};

groupshared float3 GroupTowards[RTGI::RAYS_PER_PROBE];
groupshared float4 GroupRays[RTGI::RAYS_PER_PROBE];
groupshared float2 GroupBrightness[RTGI::RAYS_PER_PROBE];                          // Of a ray, and of the stored light in its direction
groupshared Texel GroupTexels[RTGI::RADIANCE_TILE * RTGI::RADIANCE_TILE * 5 / 4];  // The tiles of level 0 and 1

namespace RTGI
{
	static const uint THREADS = 256;
	static const uint LEVEL1 = RADIANCE_TILE * RADIANCE_TILE;  // Its first texel in GroupTexels

	Texel MakeTexel(float3 radiance, float2 reach)
	{
		Texel texel = { radiance, f32tof16(reach.x) | f32tof16(reach.y) << 16 };
		return texel;
	}

	// Border texels copy an inner one, whose place without the border is inner
	float3 TexelDirection(uint2 local, uint texels, out uint2 inner)
	{
		inner = BorderSource(int2(local), int(texels)) - 1;
		return OctDecode((float2(inner) + 0.5) / float(texels) * 2.0 - 1.0);
	}

	// What a ray adds to the maps: neither back faces nor the sky, whose light is not part of them
	float3 StoredLight(float4 light)
	{
		return light.w > 0.0 && !(HasSky() && Missed(light.w)) ? light.rgb : 0.0;
	}

	// The least share of its history that the map keeps in an update. Only a few rays reach the narrow lobe of a texel, so with
	// less the reflections would change visibly at every update. For the same reason a texel only changes by a few percent
	// of what the share allows. If all rays together are much brighter or darker than the stored light in their directions,
	// the light has changed, and without a limit the texels then follow about as fast as the diffuse light. The limits are
	// relative differences of the square root. Lower ones make the reflections of still interiors less steady
	float LeastKept(uint count)
	{
		static const float UNCHANGED = 0.02, CHANGED = 0.08;
		float2 sum = 0.0;
		[loop] for (uint i = FirstLight(count); i < count; i++)
			sum += GroupBrightness[i];
		return LIGHT_KEPT * (1.0 - smoothstep(UNCHANGED, CHANGED, abs(sum.x - sum.y) / max(sum.x, 1e-6)));
	}

	// Filters a texel of a level with samples of the level before. As that is filtered already, a few in a narrow lobe are
	// enough. The variances of the two lobes add up to that of the level's own lobe
	void Coarsen(uint2 local, uint level, uint first, out float3 radiance, out float2 reach, out uint2 inner)
	{
		static const uint SAMPLES = 16;
		static const float GOLDEN_ANGLE = 2.3999632;
		uint tile = RADIANCE_TILE >> (level - 1);
		float texels = float((RADIANCE_TILE >> level) - 2), before = float(tile - 2);
		float sharpness = 1.0 / (1.0 / ((level == 1 ? LOBE_SHARPNESS : LAST_SHARPNESS) * texels * texels) - 1.0 / ((level == 1 ? FIRST_SHARPNESS : LOBE_SHARPNESS) * before * before));
		float3 direction = TexelDirection(local, uint(texels), inner), across, along;
		Basis(direction, across, along);
		radiance = 0.0;
		reach = 0.0;
		[loop] for (uint i = 0; i < SAMPLES; i++)
		{
			float cosine = 1.0 + log(1.0 - (float(i) + 0.5) / float(SAMPLES)) / sharpness, sine = sqrt(saturate(1.0 - cosine * cosine));
			float2 turn;
			sincos(float(i) * GOLDEN_ANGLE, turn.y, turn.x);
			float2 place = (OctEncode(direction * cosine + (across * turn.x + along * turn.y) * sine) * 0.5 + 0.5) * before + 0.5;
			uint2 corner = uint2(place);
			float2 f = place - float2(corner);
			[unroll] for (uint j = 0; j < 4; j++)
			{
				uint2 offset = uint2(j & 1, j >> 1), at = corner + offset;
				Texel texel = GroupTexels[first + at.x + at.y * tile];
				float weight = (offset.x ? f.x : 1.0 - f.x) * (offset.y ? f.y : 1.0 - f.y) / float(SAMPLES);
				radiance += weight * texel.radiance;
				reach += weight * f16tof32(uint2(texel.reach, texel.reach >> 16));
			}
		}
	}

	void Blend(uint entry, uint thread)
	{
		uint probe = ListedProbe(TraceList[entry]), count = RayCount(TraceList[0]), info = ProbeInfo[probe];
		uint2 corner = ProbeTile(probe) * RADIANCE_TILE;
		if (thread >= FirstLight(count) && thread < count) {
			GroupTowards[thread] = RayDirection(thread, count);
			float4 light = UnpackRay(Rays[entry * count + thread]);
			GroupRays[thread] = light;
			uint2 nearest = uint2((OctEncode(GroupTowards[thread]) * 0.5 + 0.5) * float(RADIANCE_TEXELS)) + 1;
			GroupBrightness[thread] = sqrt(float2(Color::RGBToLuminance(StoredLight(light)), Color::RGBToLuminance(RadianceRW[corner + nearest])));
		}
		GroupMemoryBarrierWithGroupSync();
		if (entry >= MOST_RAYS / count || (info & PROBE_INACTIVE))
			return;

		bool sky = HasSky();
		float history = History(info, Hysteresis, ProbeAge[probe], LeastKept(count));
		[loop] for (uint place = thread; place < RADIANCE_TILE * RADIANCE_TILE; place += THREADS)
		{
			uint2 local = uint2(place % RADIANCE_TILE, place / RADIANCE_TILE), texel = corner + local, inner;
			float3 texelDirection = TexelDirection(local, RADIANCE_TEXELS, inner);
			float weights = 0.0;
			float3 radiance = 0.0;
			float2 reach = 0.0;
			[loop] for (uint i = FirstLight(count); i < count; i++)
			{
				// Many texels have no ray inside their lobe in a single update. A wide limit lets the nearest ray fill those of new
				// probes. It hardly changes texels with a history, as its weight is tiny
				static const float LEAST_EXPONENT = -40.0;
				float exponent = (dot(texelDirection, GroupTowards[i]) - 1.0) * (FIRST_SHARPNESS * RADIANCE_TEXELS * RADIANCE_TEXELS);
				[branch] if (exponent > LEAST_EXPONENT)
				{
					float4 light = GroupRays[i];
					float weight = exp(exponent);
					radiance += weight * StoredLight(light);
					reach += weight * float2(sky && Missed(light.w) ? 1.0 : 0.0, EncodeReach(abs(light.w)));
					weights += weight;
				}
			}
			radiance /= max(weights, 1e-30);
			reach /= max(weights, 1e-30);
			// The more rays an update has for a texel, the more it changes the texel
			float kept = history / max(history + weights * (1.0 - history), 1e-6);
			radiance = lerp(radiance, RadianceRW[texel], kept);
			reach = lerp(reach, ReachRW[texel], kept);
			GroupTexels[place] = MakeTexel(radiance, reach);
			RadianceRW[texel] = StoreSmallFloat(radiance, corner + inner);
			ReachRW[texel] = StoreUnorm8(reach, corner + inner);
		}

		// The wider lobes. Both levels have fewer texels than there are threads
		GroupMemoryBarrierWithGroupSync();
		float3 radiance;
		float2 reach;
		uint2 inner;
		static const uint TILE1 = RADIANCE_TILE / 2;
		if (thread < TILE1 * TILE1) {
			uint2 local = uint2(thread % TILE1, thread / TILE1), first = corner / 2;
			Coarsen(local, 1, 0, radiance, reach, inner);
			GroupTexels[LEVEL1 + thread] = MakeTexel(radiance, reach);
			Radiance1RW[first + local] = StoreSmallFloat(radiance, first + inner);
			Reach1RW[first + local] = StoreUnorm8(reach, first + inner);
		}
		GroupMemoryBarrierWithGroupSync();
		static const uint TILE = RADIANCE_TILE / 4;
		if (thread < TILE * TILE) {
			uint2 local = uint2(thread % TILE, thread / TILE), first = corner / 4;
			Coarsen(local, 2, LEVEL1, radiance, reach, inner);
			Radiance2RW[first + local] = StoreSmallFloat(radiance, first + inner);
			Reach2RW[first + local] = StoreUnorm8(reach, first + inner);
		}
	}
}

// Filters the light of a probe's rays with three lobes for reflections: a narrow one from the rays, and wider ones from it
[numthreads(RTGI::THREADS, 1, 1)] void main(uint3 groupID : SV_GroupID, uint thread : SV_GroupIndex) {
	RTGI::Blend(groupID.x, thread);
}
