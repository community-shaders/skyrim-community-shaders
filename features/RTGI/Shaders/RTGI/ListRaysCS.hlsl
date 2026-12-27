#include "RTGI/TexelRays.hlsli"

RWStructuredBuffer<RTGI::TexelRays> RayTableRW : register(u0);

namespace RTGI
{
	// Lists the rays that reach each texel of the radiance map in one of the rotations
	TexelRays ListRays(uint rotation, uint texel)
	{
		float3 texelDirection = TexelDirection(texel);
		float4 turn = CycleRotation(rotation);
		TexelRays packed = 0;
		uint found = 0;
		[loop] for (uint ray = 0; ray < RAYS_PER_PROBE; ray++)
		{
			float weight = exp(RADIANCE_SHARPNESS * (dot(texelDirection, RayDirection(ray, turn)) - 1.0));
			[branch] if (weight > LEAST_WEIGHT && found < TEXEL_RAYS)
			{
				packed |= (uint3(0, 1, 2) == found / 2) * (PackTexelRay(ray, weight) << (found % 2 * 16));
				found++;
			}
		}
		return packed;
	}
}

[numthreads(64, 1, 1)] void main(uint index : SV_DispatchThreadID) {
	RayTableRW[index] = RTGI::ListRays(index / RTGI::RADIANCE_MAP, index % RTGI::RADIANCE_MAP);
}
