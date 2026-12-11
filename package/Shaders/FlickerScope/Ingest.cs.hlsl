// FlickerScope: the newest frame into the ring's newest slot at analysis resolution (and as RGB into the crop ring's), and its
// global stats into the readback header.
// Colour is the source's bilinear sample at the analysis pixel's center: at half resolution a 2x2 box, which absorbs TAA jitter.
// Depth and motion are the main view's, read at the render size's share of their targets (dynamic resolution). The injector
// changes this analysis copy only, never the frame that is shown.

#include "Common/OrgResources.hlsli"
#include "FlickerScope/Common.hlsli"

#define INGEST_RESOURCES(X)                                \
	X(SRV, Texture2D<float4>, SourceTexture, 0)            \
	X(SRV, Texture2D<float>, DepthTexture, 1)              \
	X(SRV, Texture2D<float2>, MotionTexture, 2)            \
	X(UAV, RWTexture2DArray<unorm float4>, ColorRing, 0)   \
	X(UAV, RWTexture2DArray<float>, DepthRing, 1)          \
	X(UAV, RWTexture2DArray<float2>, MotionRing, 2)        \
	X(UAV, RWStructuredBuffer<uint>, ListBuffer, 3)        \
	X(UAV, RWTexture2DArray<unorm float4>, CropRing, 4)    \
	X(SAMPLER, SamplerState, LinearSampler, 0)             \
	X(LATCH, FrameConstants, Frame, 0)
ORG_PUSH_BLOCK(INGEST_RESOURCES(ORG_HANDLE))
INGEST_RESOURCES(ORG_RESOURCE)

groupshared uint gsLuma;
groupshared uint gsDark;
groupshared uint gsPixels;
groupshared uint gsHistogram[16];

float3 Inject(float3 ycocg, float2 uv)
{
	const uint kind = Frame.Run.z;
	const float4 rect = Frame.InjectRect;
	const bool inside = all(uv >= rect.xy) && all(uv < rect.zw);
	const float value = Frame.InjectParam.x;
	if (kind == FS_INJECT_BLANK)
		return 0;
	if (kind == FS_INJECT_FLASH)
		return float3(saturate(ycocg.x + value), ycocg.yz);
	if (!inside)
		return ycocg;
	if (kind == FS_INJECT_VANISH)
		return float3(value, 0, 0);
	if (kind == FS_INJECT_BLIP)
		return float3(1, 0, 0);
	if (kind == FS_INJECT_SHADOW)
		return float3(ycocg.x * value, ycocg.yz * value);
	return ycocg;
}

[numthreads(8, 8, 1)] void main(uint2 tid : SV_DispatchThreadID, uint gindex : SV_GroupIndex, uint2 gid : SV_GroupID)
{
	if (gindex == 0) {
		gsLuma = 0;
		gsDark = 0;
		gsPixels = 0;
	}
	if (gindex < 16)
		gsHistogram[gindex] = 0;
	GroupMemoryBarrierWithGroupSync();

	const uint2 size = Frame.Size.xy;
	const bool inside = all(tid < size);
	if (inside) {
		const float2 uv = (float2(tid) + 0.5) * Frame.Scale.xy;
		const uint slot = Frame.Ring.x;
		float3 ycocg = ToYCoCg(saturate(SourceTexture.SampleLevel(LinearSampler, uv, 0).rgb));
		ycocg = Inject(ycocg, uv);
		ColorRing[uint3(tid, slot)] = float4(ycocg.x, ycocg.y + 0.5, ycocg.z + 0.5, 1);
		const float3 rgb = float3(ycocg.x + ycocg.y - ycocg.z, ycocg.x + ycocg.z, ycocg.x - ycocg.y - ycocg.z);
		CropRing[uint3(tid, Frame.Crop.x)] = float4(saturate(rgb), 1);

		uint2 depthSize, motionSize;
		DepthTexture.GetDimensions(depthSize.x, depthSize.y);
		MotionTexture.GetDimensions(motionSize.x, motionSize.y);
		const float2 renderUv = uv * Frame.Scale.zw;
		const uint2 depthPixel = min(uint2(renderUv * float2(depthSize)), depthSize - 1);
		const uint2 motionPixel = min(uint2(renderUv * float2(motionSize)), motionSize - 1);
		DepthRing[uint3(tid, slot)] = DepthTexture.Load(int3(depthPixel, 0));
		MotionRing[uint3(tid, slot)] = MotionTexture.Load(int3(motionPixel, 0));

		const uint luma = (uint)round(saturate(ycocg.x) * 255.0);
		InterlockedAdd(gsLuma, luma);
		InterlockedAdd(gsPixels, 1);
		if (ycocg.x < Frame.Ema.w)
			InterlockedAdd(gsDark, 1);
		InterlockedAdd(gsHistogram[min(luma >> 4, 15)], 1);
	}
	GroupMemoryBarrierWithGroupSync();

	if (gindex == 0 && gsPixels > 0) {
		InterlockedAdd(ListBuffer[FS_LUMA_SUM], gsLuma);
		InterlockedAdd(ListBuffer[FS_PIXELS], gsPixels);
		InterlockedAdd(ListBuffer[FS_DARK_PIXELS], gsDark);
		// The dHash grid cell of the group's center: the group is far smaller than a grid cell.
		const float2 center = (float2(gid * 8) + 4.0) * Frame.Scale.xy;
		const uint2 grid = min(uint2(center * float2(FS_GRID_X, FS_GRID_Y)), uint2(FS_GRID_X - 1, FS_GRID_Y - 1));
		InterlockedAdd(ListBuffer[FS_GRID + grid.y * FS_GRID_X + grid.x], gsLuma);
		InterlockedAdd(ListBuffer[FS_GRID_COUNT + grid.y * FS_GRID_X + grid.x], gsPixels);
	}
	if (gindex < 16 && gsHistogram[gindex] > 0)
		InterlockedAdd(ListBuffer[FS_HISTOGRAM + gindex], gsHistogram[gindex]);
}
