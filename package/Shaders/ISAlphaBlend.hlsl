// Drawn by EnginePorts/ImageSpace. The engine binds the sixteen tint masks anew for each draw, so the pass's latch holds their heap indices.
#define ORG_SHARED_CONSTANTS
#include "Common/OrgEngineConstants.hlsli"
#include "Common/OrgResources.hlsli"
#define ISALPHABLEND_ORG_RESOURCES(X) X(SHARED, ConstantBuffer, Shared, 0) X(SAMPLER, SamplerState, TintMask0Sampler, 0) X(SAMPLER, SamplerState, TintMask1Sampler, 1) X(SAMPLER, SamplerState, TintMask2Sampler, 2) X(SAMPLER, SamplerState, TintMask3Sampler, 3) X(SAMPLER, SamplerState, TintMask4Sampler, 4) X(SAMPLER, SamplerState, TintMask5Sampler, 5) X(SAMPLER, SamplerState, TintMask6Sampler, 6) X(SAMPLER, SamplerState, TintMask7Sampler, 7) X(SAMPLER, SamplerState, TintMask8Sampler, 8) X(SAMPLER, SamplerState, TintMask9Sampler, 9) X(SAMPLER, SamplerState, TintMask10Sampler, 10) X(SAMPLER, SamplerState, TintMask11Sampler, 11) X(SAMPLER, SamplerState, TintMask12Sampler, 12) X(SAMPLER, SamplerState, TintMask13Sampler, 13) X(SAMPLER, SamplerState, TintMask14Sampler, 14) X(SAMPLER, SamplerState, TintMask15Sampler, 15) X(LATCH, OrgEngineConstantsAt, PerGeometryAt, 2) X(LATCH, OrgEngineSourcesAt, SourcesAt, 3)
ORG_PUSH_BLOCK(ISALPHABLEND_ORG_RESOURCES(ORG_HANDLE))
ISALPHABLEND_ORG_RESOURCES(ORG_RESOURCE)

#include "Common/DummyVSTexCoord.hlsl"

typedef VS_OUTPUT PS_INPUT;

struct PS_OUTPUT
{
	float4 Color: SV_Target0;
};

#if defined(PSHADER)
static Texture2D<float4> TintMask0Tex = ResourceDescriptorHeap[OrgEngineSource(SourcesAt, 0)];
static Texture2D<float4> TintMask1Tex = ResourceDescriptorHeap[OrgEngineSource(SourcesAt, 1)];
static Texture2D<float4> TintMask2Tex = ResourceDescriptorHeap[OrgEngineSource(SourcesAt, 2)];
static Texture2D<float4> TintMask3Tex = ResourceDescriptorHeap[OrgEngineSource(SourcesAt, 3)];
static Texture2D<float4> TintMask4Tex = ResourceDescriptorHeap[OrgEngineSource(SourcesAt, 4)];
static Texture2D<float4> TintMask5Tex = ResourceDescriptorHeap[OrgEngineSource(SourcesAt, 5)];
static Texture2D<float4> TintMask6Tex = ResourceDescriptorHeap[OrgEngineSource(SourcesAt, 6)];
static Texture2D<float4> TintMask7Tex = ResourceDescriptorHeap[OrgEngineSource(SourcesAt, 7)];
static Texture2D<float4> TintMask8Tex = ResourceDescriptorHeap[OrgEngineSource(SourcesAt, 8)];
static Texture2D<float4> TintMask9Tex = ResourceDescriptorHeap[OrgEngineSource(SourcesAt, 9)];
static Texture2D<float4> TintMask10Tex = ResourceDescriptorHeap[OrgEngineSource(SourcesAt, 10)];
static Texture2D<float4> TintMask11Tex = ResourceDescriptorHeap[OrgEngineSource(SourcesAt, 11)];
static Texture2D<float4> TintMask12Tex = ResourceDescriptorHeap[OrgEngineSource(SourcesAt, 12)];
static Texture2D<float4> TintMask13Tex = ResourceDescriptorHeap[OrgEngineSource(SourcesAt, 13)];
static Texture2D<float4> TintMask14Tex = ResourceDescriptorHeap[OrgEngineSource(SourcesAt, 14)];
static Texture2D<float4> TintMask15Tex = ResourceDescriptorHeap[OrgEngineSource(SourcesAt, 15)];
static float4 Color[16] = ORG_ENGINE_ROWS16(PerGeometryAt, 0);

float3 BlendAlpha(Texture2D<float4> tintMaskTex, SamplerState tintMaskSamplerState, float2 texCoord, float4 blendColor, float3 color)
{
	float tintMask = tintMaskTex.Sample(tintMaskSamplerState, texCoord).x;
	return lerp(color, blendColor.xyz, blendColor.w * tintMask);
}

PS_OUTPUT main(PS_INPUT input)
{
	PS_OUTPUT psout;

	float3 color = 0.5.xxx;

	color = BlendAlpha(TintMask0Tex, TintMask0Sampler, input.TexCoord, Color[0], color);
	color = BlendAlpha(TintMask1Tex, TintMask1Sampler, input.TexCoord, Color[1], color);
	color = BlendAlpha(TintMask2Tex, TintMask2Sampler, input.TexCoord, Color[2], color);
	color = BlendAlpha(TintMask3Tex, TintMask3Sampler, input.TexCoord, Color[3], color);
	color = BlendAlpha(TintMask4Tex, TintMask4Sampler, input.TexCoord, Color[4], color);
	color = BlendAlpha(TintMask5Tex, TintMask5Sampler, input.TexCoord, Color[5], color);
	color = BlendAlpha(TintMask6Tex, TintMask6Sampler, input.TexCoord, Color[6], color);
	color = BlendAlpha(TintMask7Tex, TintMask7Sampler, input.TexCoord, Color[7], color);
	color = BlendAlpha(TintMask8Tex, TintMask8Sampler, input.TexCoord, Color[8], color);
	color = BlendAlpha(TintMask9Tex, TintMask9Sampler, input.TexCoord, Color[9], color);
	color = BlendAlpha(TintMask10Tex, TintMask10Sampler, input.TexCoord, Color[10], color);
	color = BlendAlpha(TintMask11Tex, TintMask11Sampler, input.TexCoord, Color[11], color);
	color = BlendAlpha(TintMask12Tex, TintMask12Sampler, input.TexCoord, Color[12], color);
	color = BlendAlpha(TintMask13Tex, TintMask13Sampler, input.TexCoord, Color[13], color);
	color = BlendAlpha(TintMask14Tex, TintMask14Sampler, input.TexCoord, Color[14], color);
	color = BlendAlpha(TintMask15Tex, TintMask15Sampler, input.TexCoord, Color[15], color);

	psout.Color = float4(color, 1);

	return psout;
}
#endif
