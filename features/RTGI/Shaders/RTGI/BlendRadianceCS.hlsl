#include "Common/Color.hlsli"
#include "RTGI/Common.hlsli"

StructuredBuffer<uint> TraceList : register(t0);
StructuredBuffer<uint2> Rays : register(t1);
StructuredBuffer<uint> ProbeInfo : register(t2);
StructuredBuffer<float> ProbeAge : register(t3);   // Seconds since the last update
StructuredBuffer<uint2> ShownRays : register(t4);  // x: light of the rays for reflections, see ResolveRaysCS.hlsl
// Radiance without the sky's, and the visibility of the sky. Only FitRadianceCS reads them
RWTexture2D<float3> RadianceRW : register(u0);
RWTexture2D<unorm float> SkyRW : register(u1);

groupshared float3 GroupTowards[RTGI::RAYS_PER_PROBE];
groupshared float4 GroupRays[RTGI::RAYS_PER_PROBE];
groupshared float2 GroupBrightness[RTGI::RAYS_PER_PROBE];  // Luminance of a ray, and of the stored light in its direction

namespace RTGI
{
	static const uint THREADS = 256;

	// What a ray adds to the radiance maps. The back of a surface is black, and the sky has its own light
	float3 StoredLight(float4 light)
	{
		return light.w > 0.0 && !(HasSky() && Missed(light.w)) ? light.rgb : 0.0;
	}

	// The least share of its history that the map keeps in an update. Only a few rays reach the narrow lobe of a texel, so with
	// less the reflections would change visibly at every update. For the same reason a texel only changes by a few percent
	// of what the share allows. Whether the light has changed is decided as for the diffuse light: by the sum of the rays of each part, and
	// that of the stored light in their directions. Sums of anything but the light itself would differ in a still scene too, as the map is
	// smoother than the rays
	float LeastKeptOfMap(uint count)
	{
		float brighter = 1.0, darker = 1.0;
		[loop] for (uint part = 0; part < RAY_PARTS; part++)
		{
			float2 sum = 0.0;
			[loop] for (uint i = FirstLight(count) + part; i < count; i += RAY_PARTS)
				sum += GroupBrightness[i];
			sum = pow(abs(sum), 1.0 / IRRADIANCE_GAMMA);
			float change = (sum.x - sum.y) / max(max(sum.x, sum.y), 1e-6);
			brighter = min(brighter, change);
			darker = min(darker, -change);
		}
		return LeastKept(max(brighter, darker));
	}

	void Blend(uint entry, uint thread)
	{
		uint probe = ListedProbe(TraceList[entry]), count = RayCount(TraceList[0]), info = ProbeInfo[probe];
		uint2 corner = ProbeTile(probe) * RADIANCE_TEXELS;
		if (thread >= FirstLight(count) && thread < count) {
			GroupTowards[thread] = RayDirection(thread, count);
			float4 light = float4(UnpackRadiance(ShownRays[entry * count + thread].x), UnpackRay(Rays[entry * count + thread]).w);
			GroupRays[thread] = light;
			uint2 nearest = min(uint2((OctEncode(GroupTowards[thread]) * 0.5 + 0.5) * float(RADIANCE_TEXELS)), RADIANCE_TEXELS - 1);
			GroupBrightness[thread] = float2(Color::RGBToLuminance(StoredLight(light)), Color::RGBToLuminance(RadianceRW[corner + nearest]));
		}
		GroupMemoryBarrierWithGroupSync();
		if (entry >= MOST_RAYS / count || (info & PROBE_INACTIVE))
			return;

		bool sky = HasSky();
		float history = History(info, Hysteresis, ProbeAge[probe], LeastKeptOfMap(count)) * StillRight(LightFade, ProbeAge[probe]);
		[branch] if (thread < RADIANCE_TEXELS * RADIANCE_TEXELS)
		{
			uint2 local = uint2(thread % RADIANCE_TEXELS, thread / RADIANCE_TEXELS), texel = corner + local;
			float3 texelDirection = OctDecode((float2(local) + 0.5) / float(RADIANCE_TEXELS) * 2.0 - 1.0);
			float weights = 0.0;
			float3 radiance = 0.0;
			float open = 0.0;
			[loop] for (uint i = FirstLight(count); i < count; i++)
			{
				// Many texels have no ray inside their lobe in a single update. A wide limit lets the nearest ray fill those of new
				// probes. It hardly changes texels with a history, as its weight is tiny
				static const float LEAST_EXPONENT = -40.0;
				float exponent = (dot(texelDirection, GroupTowards[i]) - 1.0) * (RADIANCE_SHARPNESS * RADIANCE_TEXELS * RADIANCE_TEXELS);
				[branch] if (exponent > LEAST_EXPONENT)
				{
					float4 light = GroupRays[i];
					float weight = exp(exponent);
					radiance += weight * StoredLight(light);
					open += sky && Missed(light.w) ? weight : 0.0;
					weights += weight;
				}
			}
			radiance /= max(weights, 1e-30);
			open /= max(weights, 1e-30);
			// The more rays an update has for a texel, the more it changes the texel
			float kept = history / max(history + weights * (1.0 - history), 1e-6);
			radiance = lerp(radiance, RadianceRW[texel], kept);
			open = lerp(open, SkyRW[texel], kept);
			RadianceRW[texel] = StoreSmallFloat(radiance, texel);
			SkyRW[texel] = StoreUnorm8(open, texel);
		}
	}
}

// Filters the light of a probe's rays with a narrow lobe per texel, and keeps a history
[numthreads(RTGI::THREADS, 1, 1)] void main(uint3 groupID : SV_GroupID, uint thread : SV_GroupIndex) {
	RTGI::Blend(groupID.x, thread);
}
