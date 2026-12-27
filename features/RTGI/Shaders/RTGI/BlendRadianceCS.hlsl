#include "RTGI/Common.hlsli"

StructuredBuffer<uint> TraceList : register(t0);
StructuredBuffer<uint2> Rays : register(t1);
StructuredBuffer<uint> ProbeInfo : register(t2);
RWTexture2D<float3> RadianceRW : register(u0);     // Radiance without the sky's
RWTexture2D<unorm float2> ReachRW : register(u1);  // Visibility of the sky, and the distance of what is seen, see EncodeReach

groupshared float3 GroupTowards[RTGI::RAYS_PER_PROBE];
groupshared uint2 GroupRays[RTGI::RAYS_PER_PROBE];

namespace RTGI
{
	static const uint THREADS = 256;

	void Blend(uint entry, uint thread)
	{
		uint probe = TraceList[entry], info = ProbeInfo[probe];
		uint2 corner = ProbeTile(probe) * RADIANCE_TILE;
		if (thread >= FIXED_RAYS && thread < RAYS_PER_PROBE) {
			GroupTowards[thread] = RayDirection(thread);
			GroupRays[thread] = Rays[entry * RAYS_PER_PROBE + thread];
		}
		GroupMemoryBarrierWithGroupSync();
		if (entry >= MOST_TRACED || (info & PROBE_INACTIVE))
			return;

		bool sky = HasSky();
		[loop] for (uint place = thread; place < RADIANCE_TILE * RADIANCE_TILE; place += THREADS)
		{
			uint2 local = uint2(place % RADIANCE_TILE, place / RADIANCE_TILE), texel = corner + local;
			// Texels of the border calculate the same as the inner texel that they copy
			int2 inner = int2(BorderSource(int2(local), int(RADIANCE_TEXELS))) - 1;
			float3 texelDirection = OctDecode((float2(inner) + 0.5) / float(RADIANCE_TEXELS) * 2.0 - 1.0);
			// The lobe of a texel is so narrow that some see no ray. A faint wide lobe fills these gaps in the first update
			static const float WIDE = 1e-3, WIDE_SHARPNESS = RADIANCE_SHARPNESS / 16.0;
			float narrow = 0.0, weights = 0.0;
			float3 radiance = 0.0;
			float2 reach = 0.0;
			[loop] for (uint i = FIXED_RAYS; i < RAYS_PER_PROBE; i++)
			{
				float behind = dot(texelDirection, GroupTowards[i]) - 1.0;
				[branch] if (behind > -10.0 / WIDE_SHARPNESS)
				{
					float4 light = UnpackRay(GroupRays[i]);
					float weight = exp(RADIANCE_SHARPNESS * behind);
					narrow += weight;
					weight += WIDE * exp(WIDE_SHARPNESS * behind);
					bool open = sky && Missed(light.w);
					radiance += light.w > 0.0 && !open ? weight * light.rgb : 0.0;
					reach += weight * float2(open ? 1.0 : 0.0, EncodeReach(abs(light.w)));
					weights += weight;
				}
			}
			radiance /= weights;
			reach /= weights;
			// The more rays an update has for a texel, the more it changes the texel
			float history = History(info, Smoothing), kept = info & PROBE_RELIT ? 0.0 : history / max(history + narrow * (1.0 - history), 1e-6);
			RadianceRW[texel] = StoreSmallFloat(lerp(radiance, RadianceRW[texel], kept), corner + inner);
			ReachRW[texel] = lerp(reach, ReachRW[texel], history / max(history + narrow * (1.0 - history), 1e-6));
		}
	}
}

// Filters the light of a probe's rays with a narrow lobe, for sharp reflections
[numthreads(RTGI::THREADS, 1, 1)] void main(uint3 groupID : SV_GroupID, uint thread : SV_GroupIndex) {
	RTGI::Blend(groupID.x, thread);
}
