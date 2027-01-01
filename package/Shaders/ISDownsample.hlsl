// Drawn by EnginePorts/ImageSpace, with the FrameBuffer the engine's draw had bound.
#define ORG_SHARED_CONSTANTS
#define ORG_SHARED_FRAMEBUFFER_AT PerGeometryAt
#include "Common/OrgEngineConstants.hlsli"
#include "Common/OrgResources.hlsli"
#define ISDOWNSAMPLE_ORG_RESOURCES(X) X(SHARED, ConstantBuffer, Shared, 0) X(SRV, Texture2D<float4>, SourceTex, 0) X(SAMPLER, SamplerState, SourceSampler, 0) X(LATCH, OrgEngineConstantsAt, PerGeometryAt, 2)
ORG_PUSH_BLOCK(ISDOWNSAMPLE_ORG_RESOURCES(ORG_HANDLE))
ISDOWNSAMPLE_ORG_RESOURCES(ORG_RESOURCE)

#include "Common/DummyVSTexCoord.hlsl"
#include "Common/FrameBuffer.hlsli"

typedef VS_OUTPUT PS_INPUT;

struct PS_OUTPUT
{
	float4 Color: SV_Target0;
};

#if defined(PSHADER)
// c0 packs TexelSize (xy) and SamplesCount (z, read with asuint).
static float4 OrgRow0 = OrgEngineRow(PerGeometryAt, 0);
static float2 TexelSize = OrgRow0.xy;
static uint SamplesCount = asuint(OrgRow0.z);
// Read by row, not copied to an array: see Common/OrgEngineConstants.hlsli.
float4 GetOffsetAndWeight(uint index) { return OrgEngineRow(PerGeometryAt, 1 + index); }

PS_OUTPUT main(PS_INPUT input)
{
	PS_OUTPUT psout;

	float4 downsampledColor = 0;
	for (uint sampleIndex = 0; sampleIndex < SamplesCount; ++sampleIndex) {
		float2 texCoord = GetOffsetAndWeight(sampleIndex).xy * TexelSize.xy + input.TexCoord;
		downsampledColor += SourceTex.Sample(SourceSampler, FrameBuffer::GetDynamicResolutionAdjustedScreenPosition(texCoord));
	}
	psout.Color = downsampledColor / SamplesCount;

	return psout;
}
#endif
