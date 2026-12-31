#include "Common/Color.hlsli"
#include "RTGI/Fine.hlsli"

StructuredBuffer<uint> TraceList : register(t0);
StructuredBuffer<uint2> Rays : register(t1);
StructuredBuffer<uint> ProbeInfo : register(t2);
StructuredBuffer<float> ProbeAge : register(t3);   // Seconds since the last update
StructuredBuffer<uint2> ShownRays : register(t4);  // x: light of the rays for reflections, see ResolveRaysCS.hlsl
// Radiance without the sky's, and the visibility of the sky and the distance of what is seen, see EncodeReach. Only
// FitRadianceCS reads them, and BlendFineCS for maps that begin
RWTexture2D<float3> RadianceRW : register(u0);
RWTexture2D<unorm float2> ReachRW : register(u1);

groupshared float3 GroupTowards[RTGI::RAYS_PER_PROBE];
groupshared float4 GroupRays[RTGI::RAYS_PER_PROBE];
groupshared float2 GroupBrightness[RTGI::RAYS_PER_PROBE];  // Of a ray, and of the stored light in its direction

namespace RTGI
{
	static const uint THREADS = 256;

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

	void Blend(uint entry, uint thread)
	{
		uint probe = ListedProbe(TraceList[entry]), count = RayCount(TraceList[0]), info = ProbeInfo[probe];
		uint2 corner = ProbeTile(probe) * RADIANCE_TILE;
		if (thread >= FirstLight(count) && thread < count) {
			GroupTowards[thread] = RayDirection(thread, count);
			float4 light = float4(UnpackRadiance(ShownRays[entry * count + thread].x), UnpackRay(Rays[entry * count + thread]).w);
			GroupRays[thread] = light;
			uint2 nearest = uint2((OctEncode(GroupTowards[thread]) * 0.5 + 0.5) * float(RADIANCE_TEXELS)) + 1;
			GroupBrightness[thread] = sqrt(float2(Color::RGBToLuminance(StoredLight(light)), Color::RGBToLuminance(RadianceRW[corner + nearest])));
		}
		GroupMemoryBarrierWithGroupSync();
		if (entry >= MOST_RAYS / count || (info & PROBE_INACTIVE) || (TraceList[entry] & LISTED_FINE))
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
				float exponent = (dot(texelDirection, GroupTowards[i]) - 1.0) * (RADIANCE_SHARPNESS * RADIANCE_TEXELS * RADIANCE_TEXELS);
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
			RadianceRW[texel] = StoreSmallFloat(radiance, corner + inner);
			ReachRW[texel] = StoreUnorm8(reach, corner + inner);
		}
	}
}

// Filters the light of a probe's rays with a narrow lobe per texel, and keeps a history
[numthreads(RTGI::THREADS, 1, 1)] void main(uint3 groupID : SV_GroupID, uint thread : SV_GroupIndex) {
	RTGI::Blend(groupID.x, thread);
}
