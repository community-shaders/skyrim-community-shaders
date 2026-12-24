#define ORG_SHARED_CONSTANTS
#include "Common/OrgResources.hlsli"

#define PREFILTER_NORMAL_RESOURCES(X)                \
	X(SHARED, ConstantBuffer, Shared, 0)             \
	X(EXTERN, SSGIConstants, SsgiConstants, 1)       \
	X(EXTERN, SamplerState, samplerPointClamp, 0)    \
	X(EXTERN, SamplerState, samplerLinearClamp, 1)   \
	X(SRV, Texture2D<float4>, srcNormalRoughness, 0) \
	X(UAV, RWTexture2D<unorm float2>, outNormal0, 0) \
	X(UAV, RWTexture2D<unorm float2>, outNormal1, 1) \
	X(UAV, RWTexture2D<unorm float2>, outNormal2, 2) \
	X(UAV, RWTexture2D<unorm float2>, outNormal3, 3) \
	X(UAV, RWTexture2D<unorm float2>, outNormal4, 4)
ORG_PUSH_BLOCK(PREFILTER_NORMAL_RESOURCES(ORG_HANDLE))

#include "Common/GBuffer.hlsli"
#include "ScreenSpaceGI/common.hlsli"

PREFILTER_NORMAL_RESOURCES(ORG_RESOURCE)

float2 NormalMIPFilter(float2 enc0, float2 enc1, float2 enc2, float2 enc3)
{
	float3 avg = GBuffer::DecodeNormal(enc0) + GBuffer::DecodeNormal(enc1) + GBuffer::DecodeNormal(enc2) + GBuffer::DecodeNormal(enc3);
	return GBuffer::EncodeNormal(normalize(avg));
}

#if defined(HALF_RES) || defined(QUARTER_RES)
float2 GatherNormalMIP(uint2 workingPixel, float2 frameScale)
{
	float2 uv = (workingPixel + .5) * RCP_OUT_FRAME_DIM * frameScale;
	float4 nr0 = srcNormalRoughness.GatherRed(samplerPointClamp, uv);
	float4 nr1 = srcNormalRoughness.GatherGreen(samplerPointClamp, uv);
	return NormalMIPFilter(float2(nr0.x, nr1.x), float2(nr0.y, nr1.y), float2(nr0.z, nr1.z), float2(nr0.w, nr1.w));
}
#endif

groupshared float2 g_scratchNormal[8][8];
[numthreads(8, 8, 1)] void main(uint2 dispatchThreadID : SV_DispatchThreadID, uint2 groupThreadID : SV_GroupThreadID) {
	const float2 frameScale = SsgiFrame.FrameDim * SsgiFrame.RcpTexDim;

	// MIP 0
	const uint2 baseCoord = dispatchThreadID;
	const uint2 pixCoord = baseCoord * 2;
#if defined(HALF_RES) || defined(QUARTER_RES)
	// Each working pixel gathers its own full-res footprint.
	float2 normal0 = GatherNormalMIP(pixCoord + uint2(0, 0), frameScale);
	float2 normal1 = GatherNormalMIP(pixCoord + uint2(1, 0), frameScale);
	float2 normal2 = GatherNormalMIP(pixCoord + uint2(0, 1), frameScale);
	float2 normal3 = GatherNormalMIP(pixCoord + uint2(1, 1), frameScale);
#else
	const float2 uv = (pixCoord + .5) * RCP_OUT_FRAME_DIM;

	float4 nr0 = srcNormalRoughness.GatherRed(samplerPointClamp, uv * frameScale);
	float4 nr1 = srcNormalRoughness.GatherGreen(samplerPointClamp, uv * frameScale);

	float2 normal0 = float2(nr0.w, nr1.w);
	float2 normal1 = float2(nr0.z, nr1.z);
	float2 normal2 = float2(nr0.x, nr1.x);
	float2 normal3 = float2(nr0.y, nr1.y);
#endif

	if (InsideInternalMip(pixCoord + uint2(0, 0), 0))
		outNormal0[pixCoord + uint2(0, 0)] = normal0;
	if (InsideInternalMip(pixCoord + uint2(1, 0), 0))
		outNormal0[pixCoord + uint2(1, 0)] = normal1;
	if (InsideInternalMip(pixCoord + uint2(0, 1), 0))
		outNormal0[pixCoord + uint2(0, 1)] = normal2;
	if (InsideInternalMip(pixCoord + uint2(1, 1), 0))
		outNormal0[pixCoord + uint2(1, 1)] = normal3;

	// MIP 1
	float2 nm1 = NormalMIPFilter(normal0, normal1, normal2, normal3);
	if (InsideInternalMip(baseCoord, 1))
		outNormal1[baseCoord] = nm1;
	g_scratchNormal[groupThreadID.x][groupThreadID.y] = nm1;

	GroupMemoryBarrierWithGroupSync();

	// MIP 2
	[branch] if (all((groupThreadID.xy % 2) == 0))
	{
		float2 inTL = g_scratchNormal[groupThreadID.x + 0][groupThreadID.y + 0];
		float2 inTR = g_scratchNormal[groupThreadID.x + 1][groupThreadID.y + 0];
		float2 inBL = g_scratchNormal[groupThreadID.x + 0][groupThreadID.y + 1];
		float2 inBR = g_scratchNormal[groupThreadID.x + 1][groupThreadID.y + 1];

		float2 nm2 = NormalMIPFilter(inTL, inTR, inBL, inBR);
		if (InsideInternalMip(baseCoord / 2, 2))
			outNormal2[baseCoord / 2] = nm2;
		g_scratchNormal[groupThreadID.x][groupThreadID.y] = nm2;
	}

	GroupMemoryBarrierWithGroupSync();

	// MIP 3
	[branch] if (all((groupThreadID.xy % 4) == 0))
	{
		float2 inTL = g_scratchNormal[groupThreadID.x + 0][groupThreadID.y + 0];
		float2 inTR = g_scratchNormal[groupThreadID.x + 2][groupThreadID.y + 0];
		float2 inBL = g_scratchNormal[groupThreadID.x + 0][groupThreadID.y + 2];
		float2 inBR = g_scratchNormal[groupThreadID.x + 2][groupThreadID.y + 2];

		float2 nm3 = NormalMIPFilter(inTL, inTR, inBL, inBR);
		if (InsideInternalMip(baseCoord / 4, 3))
			outNormal3[baseCoord / 4] = nm3;
		g_scratchNormal[groupThreadID.x][groupThreadID.y] = nm3;
	}

	GroupMemoryBarrierWithGroupSync();

	// MIP 4
	[branch] if (all((groupThreadID.xy % 8) == 0))
	{
		float2 inTL = g_scratchNormal[groupThreadID.x + 0][groupThreadID.y + 0];
		float2 inTR = g_scratchNormal[groupThreadID.x + 4][groupThreadID.y + 0];
		float2 inBL = g_scratchNormal[groupThreadID.x + 0][groupThreadID.y + 4];
		float2 inBR = g_scratchNormal[groupThreadID.x + 4][groupThreadID.y + 4];

		float2 nm4 = NormalMIPFilter(inTL, inTR, inBL, inBR);
		if (InsideInternalMip(baseCoord / 8, 4))
			outNormal4[baseCoord / 8] = nm4;
	}
}
