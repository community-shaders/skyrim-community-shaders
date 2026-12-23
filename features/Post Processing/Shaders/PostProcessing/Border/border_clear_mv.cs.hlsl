#include "Common/OrgResources.hlsli"

// Dual-target (Common/OrgResources.hlsli). Zeroes the motion vectors under the border, for frame generation. The motion vectors have
// the size the world drew at, which an upscaler makes smaller than the image the border is drawn on. BufferDim is that size here.
// D3D11 runs it after Post Processing's copies (Border::ClearMotionVectorsForFrameGen), the ORG chain as Border's last pass.
struct BorderConstants
{
	float4 BorderColor;  // color in xyz, depth threshold in w
	float4 Scale;        // xyzw: up, down, left, right
	float4 BufferDim;
};

#define BORDER_CLEAR_RESOURCES(X)                 \
	X(SRV, Texture2D<float>, DepthTexture, 0)     \
	X(UAV, RWTexture2D<float4>, MotionTexture, 0) \
	X(LATCH, BorderConstants, Border, 1)
ORG_PUSH_BLOCK(BORDER_CLEAR_RESOURCES(ORG_HANDLE))
BORDER_CLEAR_RESOURCES(ORG_RESOURCE)

[numthreads(8, 8, 1)] void main(uint3 DTid : SV_DispatchThreadID) {
	if (any(DTid.xy >= uint2(Border.BufferDim.xy)))
		return;

	float2 uv = (DTid.xy + 0.5f) * Border.BufferDim.zw;
#if defined(CS_ORG_BINDLESS)
	// The chain's depth covers the upscaled image.
	uint2 depthSize;
	DepthTexture.GetDimensions(depthSize.x, depthSize.y);
	float depth = DepthTexture[uint2(uv * depthSize)];
#else
	float depth = DepthTexture[DTid.xy];
#endif
	float depthThreshold = Border.BorderColor.w;
	if (depth > depthThreshold || depthThreshold == 0.0f) {
		if (uv.y < Border.Scale.x || uv.y > (1 - Border.Scale.y) || uv.x < Border.Scale.z || uv.x > (1 - Border.Scale.w)) {
			MotionTexture[DTid.xy] = float4(0.0, 0.0, 0.0, 1.0);
		}
	}
}
