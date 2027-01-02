// The lens flare visibility pass: one texel per light, how much of the light the depth leaves visible. ISLensFlare.hlsl draws the sprites
// that read it.
#define ORG_SHARED_CONSTANTS
#define ORG_SHARED_FRAMEBUFFER_AT PerGeometryAt
#include "Common/OrgEngineConstants.hlsli"
#include "Common/OrgResources.hlsli"
#define LENSFLARE_ORG_RESOURCES(X) X(SHARED, ConstantBuffer, Shared, 0) X(SRV, Texture2D<float4>, DepthTex, 0) X(SAMPLER, SamplerState, DepthSampler, 0) X(LATCH, OrgEngineConstantsAt, PerGeometryAt, 2)
ORG_PUSH_BLOCK(LENSFLARE_ORG_RESOURCES(ORG_HANDLE))
LENSFLARE_ORG_RESOURCES(ORG_RESOURCE)

#include "Common/FlareOcclusion.hlsli"
#include "Common/FrameBuffer.hlsli"

struct VS_OUTPUT
{
	float4 Position: SV_POSITION0;
};

typedef VS_OUTPUT PS_INPUT;

struct PS_OUTPUT
{
	float4 Visibility: SV_Target0;
};

#if defined(PSHADER)
static const uint MaxLights = 16;

PS_OUTPUT main(PS_INPUT input)
{
	PS_OUTPUT psout;

	// The target is one texel per light
	float4 light = OrgEngineRow(PerGeometryAt, min(uint(input.Position.x), MaxLights - 1));
	uint visibleSamples = 0;
	[unroll] for (uint i = 0; i < FlareOcclusion::SampleCount; i++)
	{
		// Off-screen taps count as visible, matching the sun glare
		float2 sampleUV = light.xy + FlareOcclusion::GetSampleOffset(i);
		visibleSamples += FrameBuffer::IsOutsideFrame(sampleUV) ||
		                  DepthTex.Sample(DepthSampler, FrameBuffer::GetDynamicResolutionAdjustedScreenPosition(sampleUV)).x >= light.z;
	}
	psout.Visibility = FlareOcclusion::GetVisibility(visibleSamples);
	return psout;
}
#endif
