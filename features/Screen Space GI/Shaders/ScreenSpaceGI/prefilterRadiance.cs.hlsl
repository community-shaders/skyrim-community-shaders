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
	const float2 frameScale = SsgiFrame.FrameDim * SsgiFrame.RcpTexDim;

	// MIP 0
	const uint2 baseCoord = dispatchThreadID;
	const uint2 pixCoord = baseCoord * 2;
	// The dispatch is rounded up to 16 pixels, so the last groups pass the frame (at 640x360, rows 360-367). The radiance pass
	// wrote only the frame: past it the texture holds whatever its memory held last (on the render graph, another transient's
	// data). Clamp the 2x2 gather to the frame; the mips past it repeat the edge.
	const uint2 readCoord = min(pixCoord, max(uint2(OUT_FRAME_DIM), 2) - 2);
#if INTERNAL_SIZED
	const float2 texUV = (readCoord + .5) * RCP_INTERNAL_TEX_DIM;
#else
	const float2 texUV = (readCoord + .5) * SsgiFrame.RcpFrameDim * frameScale;
#endif

	float4 rad0 = srcRadiance.GatherRed(samplerPointClamp, texUV);
	float4 rad1 = srcRadiance.GatherGreen(samplerPointClamp, texUV);
	float4 rad2 = srcRadiance.GatherBlue(samplerPointClamp, texUV);

	float3 radiance0 = float3(rad0.w, rad1.w, rad2.w);
	float3 radiance1 = float3(rad0.z, rad1.z, rad2.z);
	float3 radiance2 = float3(rad0.x, rad1.x, rad2.x);
	float3 radiance3 = float3(rad0.y, rad1.y, rad2.y);

	if (InsideInternalMip(pixCoord + uint2(0, 0), 0))
		outRadiance0[pixCoord + uint2(0, 0)] = radiance0;
	if (InsideInternalMip(pixCoord + uint2(1, 0), 0))
		outRadiance0[pixCoord + uint2(1, 0)] = radiance1;
	if (InsideInternalMip(pixCoord + uint2(0, 1), 0))
		outRadiance0[pixCoord + uint2(0, 1)] = radiance2;
	if (InsideInternalMip(pixCoord + uint2(1, 1), 0))
		outRadiance0[pixCoord + uint2(1, 1)] = radiance3;

	// MIP 1
	float3 rm1 = RadianceMIPFilter(radiance0, radiance1, radiance2, radiance3);
	if (InsideInternalMip(baseCoord, 1))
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
		if (InsideInternalMip(baseCoord / 2, 2))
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
		if (InsideInternalMip(baseCoord / 4, 3))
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
		if (InsideInternalMip(baseCoord / 8, 4))
			outRadiance4[baseCoord / 8] = rm4;
	}
}