#if defined(CS_ORG_BINDLESS)
// The ORG build (Features/VolumetricLighting/ORGVolumetricLighting): the textures from the heap, SharedData from the shared
// constants, and VLData from the port's latch. CBSize and the samplers are never read.
#	define ORG_SHARED_CONSTANTS
#	include "Common/OrgResources.hlsli"

struct VolumetricLightingBlurConstants
{
	int2 screenSize;
	int2 screenSizeMin1;
};

#	define VL_BLUR_RESOURCES(X)                       		X(SHARED, ConstantBuffer, Shared, 0)           		X(SRV, Texture2D<float>, InVLTexture, 0)       		X(SRV, Texture2D<float>, DepthTexture, 1)      		X(UAV, RWTexture2D<float>, OutVLTexture, 0)    		X(LATCH, VolumetricLightingBlurConstants, VLData, 1)
ORG_PUSH_BLOCK(VL_BLUR_RESOURCES(ORG_HANDLE))
VL_BLUR_RESOURCES(ORG_RESOURCE)

static int2 screenSize = VLData.screenSize;
static int2 screenSizeMin1 = VLData.screenSizeMin1;
#endif

#include "Common/SharedData.hlsli"

#if !defined(CS_ORG_BINDLESS)
Texture2D<float> InVLTexture : register(t0);
Texture2D<float> DepthTexture : register(t1);
SamplerState LinearSampler : register(s0);
SamplerState PointSampler : register(s1);
RWTexture2D<float> OutVLTexture : register(u0);
#endif

#ifndef TG_DIM
#	define TG_DIM 256
#endif

#ifndef WINDOW
#	define WINDOW 12
#endif

#if !defined(CS_ORG_BINDLESS)
cbuffer CBSize : register(b0)
{
	float4 invSize;
	float4 maxUV;
}

cbuffer VLData : register(b1)
{
	int2 screenSize;
	int2 screenSizeMin1;
}
#endif

// The input carries ISApplyVolumetricLighting's 8x8 Bayer dither. Taps at even offsets all see
// the same pixel parity, so its 2x2 checkerboard would pass through. These offsets land on
// residues 0-3 mod 4 with equal total weight, which cancels the 2x2 and 4x4 Bayer levels in each
// pass; only the faint 8x8 level remains. Five taps is the fewest a symmetric kernel can do it with.
static const int TapOffsets[5] = { -10, -5, 0, 5, 10 };
static const float TapWeights[5] = { 0.125, 0.25, 0.25, 0.25, 0.125 };
// Relative linear-depth difference range over which a tap fades out, so rejection is the same near and far.
static const float DepthRejectStart = 0.1;
static const float DepthRejectEnd = 0.3;

groupshared float vl[TG_DIM];
groupshared float depth[TG_DIM];

[numthreads(TG_DIM, 1, 1)] void main(uint3 groupThreadId : SV_GroupThreadID, uint3 groupId : SV_GroupID) {
	int idx = groupThreadId.x;
	int base = idx - WINDOW;
	int x = groupId.x * (TG_DIM - WINDOW * 2) + base;
	int y = groupId.y;

	// screenSize bounds the dynamic resolution render area; clamp to it so the halo lanes
	// replicate the edge instead of reading stale pixels from outside it.
	int2 pix = clamp(int2(x, y), 0, screenSizeMin1.xy);
	float vlValue = InVLTexture[pix];
	vl[idx] = vlValue;
	float depthValue = SharedData::GetScreenDepth(DepthTexture[pix]);
	depth[idx] = depthValue;

	GroupMemoryBarrierWithGroupSync();

	if (base >= 0 && base < TG_DIM - WINDOW * 2 && all(int2(x, y) <= screenSizeMin1.xy)) {
		float rcpCenterDepth = rcp(max(depthValue, 1e-4));

		// The center tap always has full weight, so weightSum is never zero.
		float weightedSum = 0.0;
		float weightSum = 0.0;
		[unroll] for (uint i = 0; i < 5; i++)
		{
			int tap = idx + TapOffsets[i];
			float relativeDelta = abs(depth[tap] - depthValue) * rcpCenterDepth;
			float weight = TapWeights[i] * (1.0 - smoothstep(DepthRejectStart, DepthRejectEnd, relativeDelta));
			weightedSum += weight * vl[tap];
			weightSum += weight;
		}

		OutVLTexture[int2(x, y)] = weightedSum / weightSum;
	}
}
