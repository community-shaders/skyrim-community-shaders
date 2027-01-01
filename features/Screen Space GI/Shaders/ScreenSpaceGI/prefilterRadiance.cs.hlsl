///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
// Copyright (C) 2016-2021, Intel Corporation
//
// SPDX-License-Identifier: MIT
///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
//
// XeGTAO is based on GTAO/GTSO "Jimenez et al. / Practical Real-Time Strategies for Accurate Indirect Occlusion",
// https://www.activision.com/cdn/research/Practical_Real_Time_Strategies_for_Accurate_Indirect_Occlusion_NEW%20VERSION_COLOR.pdf
//
// Implementation:  Filip Strugar (filip.strugar@intel.com), Steve Mccalla <stephen.mccalla@intel.com>         (\_/)
// Version:         (see XeGTAO.h)                                                                            (='.'=)
// Details:         https://github.com/GameTechDev/XeGTAO                                                     (")_(")
//
///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

#define ORG_SHARED_CONSTANTS
#include "Common/OrgResources.hlsli"

#define PREFILTER_RADIANCE_RESOURCES(X)            \
	X(SHARED, ConstantBuffer, Shared, 0)           \
	X(EXTERN, SSGIConstants, SsgiConstants, 1)     \
	X(EXTERN, SamplerState, samplerPointClamp, 0)  \
	X(EXTERN, SamplerState, samplerLinearClamp, 1) \
	X(SRV, Texture2D<float3>, srcRadiance, 0)      \
	X(UAV, RWTexture2D<float3>, outRadiance0, 0)   \
	X(UAV, RWTexture2D<float3>, outRadiance1, 1)   \
	X(UAV, RWTexture2D<float3>, outRadiance2, 2)   \
	X(UAV, RWTexture2D<float3>, outRadiance3, 3)   \
	X(UAV, RWTexture2D<float3>, outRadiance4, 4)
ORG_PUSH_BLOCK(PREFILTER_RADIANCE_RESOURCES(ORG_HANDLE))

#include "ScreenSpaceGI/common.hlsli"

PREFILTER_RADIANCE_RESOURCES(ORG_RESOURCE)

float3 RadianceMIPFilter(float3 radiance0, float3 radiance1, float3 radiance2, float3 radiance3)
{
	// Linear filtering for radiance - simple average
	return (radiance0 + radiance1 + radiance2 + radiance3) * 0.25;
}

groupshared float3 g_scratchRadiance[8][8];
[numthreads(8, 8, 1)] void main(uint2 dispatchThreadID : SV_DispatchThreadID, uint2 groupThreadID : SV_GroupThreadID) {
	// MIP 0
	const uint2 baseCoord = dispatchThreadID;
	const uint2 pixCoord = baseCoord * 2;
	// The dispatch is rounded up to 16 pixels, so the last groups pass the frame (at 640x360, rows 360-367). The radiance pass
	// wrote only the frame: past it the texture holds whatever its memory held last (on the render graph, another transient's
	// data). Each texel is clamped to the frame on its own, since an odd frame size ends in the middle of a 2x2 quad. The mips past
	// the frame repeat its edge.
	const uint2 last = OutFrameLastTexel();
	const uint2 first = min(pixCoord, last);
	const uint2 second = min(pixCoord + 1, last);

	float3 radiance0 = srcRadiance[first];
	float3 radiance1 = srcRadiance[uint2(second.x, first.y)];
	float3 radiance2 = srcRadiance[uint2(first.x, second.y)];
	float3 radiance3 = srcRadiance[second];

	outRadiance0[pixCoord + uint2(0, 0)] = radiance0;
	outRadiance0[pixCoord + uint2(1, 0)] = radiance1;
	outRadiance0[pixCoord + uint2(0, 1)] = radiance2;
	outRadiance0[pixCoord + uint2(1, 1)] = radiance3;

	// MIP 1
	float3 rm1 = RadianceMIPFilter(radiance0, radiance1, radiance2, radiance3);
	outRadiance1[baseCoord] = rm1;
	g_scratchRadiance[groupThreadID.x][groupThreadID.y] = rm1;

	GroupMemoryBarrierWithGroupSync();

	// MIP 2
	[branch] if (all((groupThreadID.xy % 2) == 0))
	{
		float3 inTL = g_scratchRadiance[groupThreadID.x + 0][groupThreadID.y + 0];
		float3 inTR = g_scratchRadiance[groupThreadID.x + 1][groupThreadID.y + 0];
		float3 inBL = g_scratchRadiance[groupThreadID.x + 0][groupThreadID.y + 1];
		float3 inBR = g_scratchRadiance[groupThreadID.x + 1][groupThreadID.y + 1];

		float3 rm2 = RadianceMIPFilter(inTL, inTR, inBL, inBR);
		outRadiance2[baseCoord / 2] = rm2;
		g_scratchRadiance[groupThreadID.x][groupThreadID.y] = rm2;
	}

	GroupMemoryBarrierWithGroupSync();

	// MIP 3
	[branch] if (all((groupThreadID.xy % 4) == 0))
	{
		float3 inTL = g_scratchRadiance[groupThreadID.x + 0][groupThreadID.y + 0];
		float3 inTR = g_scratchRadiance[groupThreadID.x + 2][groupThreadID.y + 0];
		float3 inBL = g_scratchRadiance[groupThreadID.x + 0][groupThreadID.y + 2];
		float3 inBR = g_scratchRadiance[groupThreadID.x + 2][groupThreadID.y + 2];

		float3 rm3 = RadianceMIPFilter(inTL, inTR, inBL, inBR);
		outRadiance3[baseCoord / 4] = rm3;
		g_scratchRadiance[groupThreadID.x][groupThreadID.y] = rm3;
	}

	GroupMemoryBarrierWithGroupSync();

	// MIP 4
	[branch] if (all((groupThreadID.xy % 8) == 0))
	{
		float3 inTL = g_scratchRadiance[groupThreadID.x + 0][groupThreadID.y + 0];
		float3 inTR = g_scratchRadiance[groupThreadID.x + 4][groupThreadID.y + 0];
		float3 inBL = g_scratchRadiance[groupThreadID.x + 0][groupThreadID.y + 4];
		float3 inBR = g_scratchRadiance[groupThreadID.x + 4][groupThreadID.y + 4];

		float3 rm4 = RadianceMIPFilter(inTL, inTR, inBL, inBR);
		outRadiance4[baseCoord / 8] = rm4;
	}
}