#include "Common/Color.hlsli"
#include "RTGI/Common.hlsli"

StructuredBuffer<uint> TraceList : register(t0);
StructuredBuffer<uint2> Rays : register(t1);
StructuredBuffer<uint> ProbeInfo : register(t2);
StructuredBuffer<float> ProbeAge : register(t3);  // Seconds since the last update
RWTexture2D<unorm float4> IrradianceRW : register(u0);

groupshared float3 GroupTexels[RTGI::IRRADIANCE_TILE * RTGI::IRRADIANCE_TILE];
groupshared float3 GroupTowards[RTGI::RAYS_PER_PROBE];
groupshared float4 GroupRays[RTGI::RAYS_PER_PROBE];

namespace RTGI
{
	static const uint THREADS = IRRADIANCE_TILE * IRRADIANCE_TILE;

	// The share of its history that a texel keeps. It follows a large darkening at once, and a sudden brightening slowly, as
	// that may come from a few bright rays. The limits are those of the DDGI SDK, whose map holds the fifth root of half the
	// mean light
	float TexelHistory(uint info, float3 value, float3 previous, float seconds)
	{
		static const float DARKENING = 0.25, FASTER = 0.75, BRIGHTENING = 0.10, SLOWER = 0.25;
		float3 change = (value - previous) * pow(0.5 * MOST_IRRADIANCE, 1.0 / IRRADIANCE_GAMMA);
		float kept = any(previous) ? Hysteresis : 0.0, least = any(previous) ? LIGHT_KEPT : 0.0;
		if (min(change.r, min(change.g, change.b)) < -DARKENING) {
			kept = max(kept - FASTER, 0.0);
			least = 0.0;
		}
		if (Color::RGBToLuminance(change) > BRIGHTENING)
			kept = 1.0 - SLOWER * (1.0 - kept);
		return History(info, kept, seconds, least);
	}

	void Blend(uint entry, uint2 local, uint index)
	{
		uint probe = ListedProbe(TraceList[entry]), count = RayCount(TraceList[0]), info = ProbeInfo[probe];
		uint2 texel = ProbeTile(probe) * IRRADIANCE_TILE + local;
		[loop] for (uint ray = FirstLight(count) + index; ray < count; ray += THREADS)
		{
			GroupTowards[ray] = RayDirection(ray, count);
			GroupRays[ray] = UnpackRay(Rays[entry * count + ray]);
		}
		GroupMemoryBarrierWithGroupSync();

		int2 inner = int2(local) - 1;
		bool inside = all(inner >= 0) && all(inner < int(IRRADIANCE_TEXELS));
		float3 value = 0.0;
		[branch] if (inside)
		{
			float3 texelDirection = OctDecode((float2(inner) + 0.5) / float(IRRADIANCE_TEXELS) * 2.0 - 1.0);
			float4 sum = 0.0;
			[loop] for (uint i = FirstLight(count); i < count; i++)
			{
				float4 light = GroupRays[i];
				float weight = max(dot(texelDirection, GroupTowards[i]), 0.0);
				sum += light.w > 0.0 ? weight * float4(light.rgb, 1.0) : 0.0;  // Back faces are left out
			}
			value = EncodeLight(sum.rgb / max(sum.w, 1e-4));

			float3 previous = IrradianceRW[texel].rgb;
			float history = TexelHistory(info, value, previous, ProbeAge[probe]);
			value = StoreUnorm10(lerp(value, previous, history), texel);
		}
		GroupTexels[index] = value;
		GroupMemoryBarrierWithGroupSync();
		if (!inside) {
			uint2 source = BorderSource(int2(local), int(IRRADIANCE_TEXELS));
			value = GroupTexels[source.y * IRRADIANCE_TILE + source.x];
		}
		if (entry < MOST_RAYS / count && !(info & PROBE_INACTIVE) && !(TraceList[entry] & LISTED_FINE))
			IrradianceRW[texel] = float4(value, 1.0);
	}
}

// Averages the light of a probe's rays over the hemisphere around each texel's direction
[numthreads(RTGI::IRRADIANCE_TILE, RTGI::IRRADIANCE_TILE, 1)] void main(uint3 groupID : SV_GroupID, uint3 local : SV_GroupThreadID, uint index : SV_GroupIndex) {
	RTGI::Blend(groupID.x, local.xy, index);
}
