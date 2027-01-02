struct VS_OUTPUT
{
	float4 Position: SV_POSITION;
	float2 TexCoord: TEXCOORD;
};

#if defined(PSHADER)
#	define ORG_SHARED_CONSTANTS
#	include "Common/OrgResources.hlsli"

// Must match Upscaling::JitterCB.
struct JitterConstants
{
	float2 jitter;
	float2 pad0;
};

// The render-sized main depth sampled into the display-sized one. The jitter comes from the run's latch region
// (Upscaling/UpscalingPasses.cpp).
#	define DEPTH_UPSCALE_RESOURCES(X)             \
		X(SHARED, ConstantBuffer, Shared, 0)       \
		X(SRV, Texture2D<float>, DepthTex, 0)      \
		X(SAMPLER, SamplerState, LinearSampler, 0) \
		X(LATCH, JitterConstants, Jitter, 0)
ORG_PUSH_BLOCK(DEPTH_UPSCALE_RESOURCES(ORG_HANDLE))

#	include "Common/FrameBuffer.hlsli"
#	include "Common/SharedData.hlsli"

DEPTH_UPSCALE_RESOURCES(ORG_RESOURCE)

float main(VS_OUTPUT input) : SV_Depth
{
	float2 originalUV = FrameBuffer::GetDynamicResolutionAdjustedScreenPosition(input.TexCoord);

	// Remove jitter offset to get the correct sampling coordinates
	float2 uv = originalUV - (Jitter.jitter * SharedData::BufferDim.zw);

	// Clamp to the frame.
	uv = FrameBuffer::ClampDynamicResolutionAdjustedScreenPosition(uv);

	return DepthTex.SampleLevel(LinearSampler, uv, 0);
}

#endif
