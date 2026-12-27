#include "RTGI/Common.hlsli"

StructuredBuffer<uint> TraceList : register(t0);
StructuredBuffer<uint2> Rays : register(t1);
StructuredBuffer<uint> ProbeInfo : register(t2);
RWTexture2D<unorm float4> IrradianceRW : register(u0);

groupshared float3 GroupTexels[RTGI::IRRADIANCE_TILE * RTGI::IRRADIANCE_TILE];
groupshared float3 GroupTowards[RTGI::RAYS_PER_PROBE];
groupshared uint2 GroupRays[RTGI::RAYS_PER_PROBE];

namespace RTGI
{
	static const uint THREADS = IRRADIANCE_TILE * IRRADIANCE_TILE;

	void Blend(uint entry, uint2 local, uint index)
	{
		uint probe = TraceList[entry], info = ProbeInfo[probe];
		uint2 texel = ProbeTile(probe) * IRRADIANCE_TILE + local;
		[loop] for (uint ray = FIXED_RAYS + index; ray < RAYS_PER_PROBE; ray += THREADS)
		{
			GroupTowards[ray] = RayDirection(ray);
			GroupRays[ray] = Rays[entry * RAYS_PER_PROBE + ray];
		}
		GroupMemoryBarrierWithGroupSync();

		int2 inner = int2(local) - 1;
		bool inside = all(inner >= 0) && all(inner < int(IRRADIANCE_TEXELS));
		float3 value = 0.0;
		[branch] if (inside)
		{
			float3 texelDirection = OctDecode((float2(inner) + 0.5) / float(IRRADIANCE_TEXELS) * 2.0 - 1.0);
			float4 sum = 0.0;
			[loop] for (uint i = FIXED_RAYS; i < RAYS_PER_PROBE; i++)
			{
				float4 light = UnpackRay(GroupRays[i]);
				float weight = max(dot(texelDirection, GroupTowards[i]), 0.0);
				sum += light.w > 0.0 ? weight * float4(light.rgb, 1.0) : 0.0;  // Back faces are left out
			}
			value = EncodeIrradiance(sum.rgb / max(sum.w, 1e-4));

			// A large change is taken over at once. Relative to the brighter value, as places range from caves to sunlight
			static const float LARGE_CHANGE = 0.08;  // In the map's encoding: about a third of the light
			float3 previous = IrradianceRW[texel].rgb, brighter = max(max(value, previous), 1e-3), change = abs(value - previous) / brighter;
			bool keeps = !(info & PROBE_RELIT) && max(change.r, max(change.g, change.b)) < LARGE_CHANGE;
			value = StoreUnorm10(lerp(value, previous, keeps ? History(info, Smoothing) : 0.0), texel);
		}
		GroupTexels[index] = value;
		GroupMemoryBarrierWithGroupSync();
		if (!inside) {
			uint2 source = BorderSource(int2(local), int(IRRADIANCE_TEXELS));
			value = GroupTexels[source.y * IRRADIANCE_TILE + source.x];
		}
		if (entry < MOST_TRACED && !(info & PROBE_INACTIVE))
			IrradianceRW[texel] = float4(value, 1.0);
	}
}

// Averages the light of a probe's rays over the hemisphere around each texel's direction
[numthreads(RTGI::IRRADIANCE_TILE, RTGI::IRRADIANCE_TILE, 1)] void main(uint3 groupID : SV_GroupID, uint3 local : SV_GroupThreadID, uint index : SV_GroupIndex) {
	RTGI::Blend(groupID.x, local.xy, index);
}
