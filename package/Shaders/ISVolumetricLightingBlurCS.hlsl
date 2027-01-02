// Dispatched by Features/VolumetricLighting/VolumetricLightingPasses: across with HORIZONTAL, down without. WINDOW is VolumetricLighting::BlurWindow.
#define ORG_SHARED_CONSTANTS
#include "Common/OrgResources.hlsli"
#include "Common/VolumetricLightingConstants.hlsli"

#define VL_BLUR_RESOURCES(X) X(SHARED, ConstantBuffer, Shared, 0) X(SRV, Texture2D<float>, InVLTexture, 0) X(SRV, Texture2D<float>, DepthTexture, 1) X(UAV, RWTexture2D<float>, OutVLTexture, 0) X(LATCH, VolumetricLightingBlurConstants, VLData, 1)
ORG_PUSH_BLOCK(VL_BLUR_RESOURCES(ORG_HANDLE))
VL_BLUR_RESOURCES(ORG_RESOURCE)

static int2 screenSize = VLData.screenSize;
static int2 screenSizeMin1 = VLData.screenSizeMin1;

#include "Common/SharedData.hlsli"

#define TG_DIM 256

#ifdef HORIZONTAL
#	define TG_SIZE TG_DIM, 1, 1
#else
#	define TG_SIZE 1, TG_DIM, 1
#endif

// The input carries ISApplyVolumetricLighting's 8x8 Bayer dither. Taps at even offsets all see
// the same pixel parity, so its 2x2 checkerboard would pass through. With an odd spacing they land on
// residues 0-3 mod 4 with equal total weight, which cancels the 2x2 and 4x4 Bayer levels in each
// pass; only the faint 8x8 level remains. Five taps is the fewest a symmetric kernel can do it with.
static const int TapSteps[5] = { -2, -1, 0, 1, 2 };
static const float TapWeights[5] = { 0.125, 0.25, 0.25, 0.25, 0.125 };
// Rows of the High quality VL volume, taps about one of its cells apart hide the depth slice pattern
static const uint VolumeHeight = 192;
static const uint MinTapSpacing = 5;
// Largest odd spacing that keeps the outer taps inside the window
static const uint MaxTapSpacing = (WINDOW / 2 - 1) | 1;
// Relative linear-depth difference range over which a tap fades out, so rejection is the same near and far.
static const float DepthRejectStart = 0.1;
static const float DepthRejectEnd = 0.3;

groupshared float vl[TG_DIM];
groupshared float depth[TG_DIM];

[numthreads(TG_SIZE)] void main(uint3 groupThreadId : SV_GroupThreadID, uint3 groupId : SV_GroupID) {
#ifdef HORIZONTAL
	int idx = groupThreadId.x;
	int base = idx - WINDOW;
	int x = groupId.x * (TG_DIM - WINDOW * 2) + base;
	int y = groupId.y;
#else
	int idx = groupThreadId.y;
	int base = idx - WINDOW;
	int x = groupId.x;
	int y = groupId.y * (TG_DIM - WINDOW * 2) + base;
#endif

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
		int tapSpacing = clamp((uint(screenSize.y) / VolumeHeight) | 1, MinTapSpacing, MaxTapSpacing);

		// The center tap always has full weight, so weightSum is never zero.
		float weightedSum = 0.0;
		float weightSum = 0.0;
		[unroll] for (uint i = 0; i < 5; i++)
		{
			int tap = idx + TapSteps[i] * tapSpacing;
			float relativeDelta = abs(depth[tap] - depthValue) * rcpCenterDepth;
			float weight = TapWeights[i] * (1.0 - smoothstep(DepthRejectStart, DepthRejectEnd, relativeDelta));
			weightedSum += weight * vl[tap];
			weightSum += weight;
		}

		OutVLTexture[int2(x, y)] = weightedSum / weightSum;
	}
}
