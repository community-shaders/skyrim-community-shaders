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

	// The share of its history that a texel keeps. If every part of the rays finds it darker or brighter than it was, the light
	// has changed, and the texel follows without the usual limit, see LeastKept, after a large darkening at once. If only some find it
	// brighter, that may come from a few bright rays, and it follows slowly as long as updates are less than about 0.6 seconds apart. All
	// changes are relative to the light, in its encoding: 0.25 is three quarters of it. With fixed limits, as in the DDGI SDK, probes would
	// hold on to their light at dusk and stay dark at dawn, each for another time
	float TexelHistory(uint info, float brightness, float darkest, float brightest, float previous, float seconds)
	{
		static const float DARKENING = 0.25, FASTER = 0.75, BRIGHTENING = 0.10, SLOWER = 0.25;
		if (previous <= 0.0)
			return 0.0;
		float changed = max(darkest - previous, previous - brightest) / max(brightness, previous), kept = Hysteresis;
		float least = LeastKept(changed);
		if (previous - brightest > DARKENING * previous)
			kept -= FASTER;
		else if (darkest <= previous && brightness - previous > BRIGHTENING * brightness)
			kept = 1.0 - SLOWER * (1.0 - kept);
		return History(info, kept, seconds, least) * StillRight(LightFade, seconds);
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
			float darkest = 1.0, brightest = 0.0;
			[loop] for (uint part = 0; part < RAY_PARTS; part++)
			{
				float4 partSum = 0.0;
				[loop] for (uint i = FirstLight(count) + part; i < count; i += RAY_PARTS)
				{
					float4 light = GroupRays[i];
					float weight = max(dot(texelDirection, GroupTowards[i]), 0.0);
					partSum += light.w > 0.0 ? weight * float4(light.rgb, 1.0) : 0.0;  // Back faces are left out
				}
				sum += partSum;
				float found = Color::RGBToLuminance(EncodeLight(partSum.rgb / max(partSum.w, 1e-4)));
				darkest = min(darkest, found);
				brightest = max(brightest, found);
			}
			value = EncodeLight(sum.rgb / max(sum.w, 1e-4));

			float3 previous = IrradianceRW[texel].rgb;
			float history = TexelHistory(info, Color::RGBToLuminance(value), darkest, brightest, Color::RGBToLuminance(previous), ProbeAge[probe]);
			value = StoreUnorm10(lerp(value, previous, history), texel);
		}
		GroupTexels[index] = value;
		GroupMemoryBarrierWithGroupSync();
		if (!inside) {
			uint2 source = BorderSource(int2(local), int(IRRADIANCE_TEXELS));
			value = GroupTexels[source.y * IRRADIANCE_TILE + source.x];
		}
		if (entry < MOST_RAYS / count && !(info & PROBE_INACTIVE))
			IrradianceRW[texel] = float4(value, 1.0);
	}
}

// Averages the light of a probe's rays over the hemisphere around each texel's direction
[numthreads(RTGI::IRRADIANCE_TILE, RTGI::IRRADIANCE_TILE, 1)] void main(uint3 groupID : SV_GroupID, uint3 local : SV_GroupThreadID, uint index : SV_GroupIndex) {
	RTGI::Blend(groupID.x, local.xy, index);
}
