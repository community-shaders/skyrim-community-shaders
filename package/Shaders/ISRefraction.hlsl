// Drawn by EnginePorts/ImageSpace, with the FrameBuffer the engine's draw had bound.
#define ORG_SHARED_CONSTANTS
#define ORG_SHARED_FRAMEBUFFER_AT PerGeometryAt
#include "Common/OrgEngineConstants.hlsli"
#include "Common/OrgResources.hlsli"
#define ISREFRACTION_ORG_RESOURCES(X) X(SHARED, ConstantBuffer, Shared, 0) X(SRV, Texture2D<float4>, Src0Tex, 0) X(SRV, Texture2D<float4>, Src1Tex, 1) X(SAMPLER, SamplerState, Src0Sampler, 0) X(SAMPLER, SamplerState, Src1Sampler, 1) X(LATCH, OrgEngineConstantsAt, PerGeometryAt, 2)
ORG_PUSH_BLOCK(ISREFRACTION_ORG_RESOURCES(ORG_HANDLE))
ISREFRACTION_ORG_RESOURCES(ORG_RESOURCE)

#include "Common/Color.hlsli"
#include "Common/DummyVSTexCoord.hlsl"
#include "Common/FrameBuffer.hlsli"
#include "Common/SharedData.hlsli"

typedef VS_OUTPUT PS_INPUT;

struct PS_OUTPUT
{
	float4 Color: SV_Target0;
};

#if defined(PSHADER)
static float4 Tint = OrgEngineRow(PerGeometryAt, 0);

float2 GetRefractedTexCoord(float2 texCoordOriginal, float3 normalOriginal)
{
	float2 texCoord = texCoordOriginal + float2(-1, 1) * (2 * (0.05 * normalOriginal.z) * (normalOriginal.xy - 0.5));
	float2 texCoordClamped = texCoord > 0.85 ? lerp(0.85, texCoord, 0.78) : texCoord;
	texCoordClamped = texCoord < 0.15 ? lerp(0.15, texCoord, 0.78) : texCoordClamped;
	return FrameBuffer::GetDynamicResolutionAdjustedScreenPosition(lerp(texCoord, texCoordClamped, normalOriginal.z));
}

// The UV of the refraction normals behind a UV of the image. They are render-size and jittered; the image is upscaled and is not.
float2 GetNormalsTexCoord(float2 texCoord)
{
	return FrameBuffer::ClampDynamicResolutionAdjustedScreenPosition(texCoord - PerGeometryAt.JitterUv);
}

PS_OUTPUT main(PS_INPUT input)
{
	PS_OUTPUT psout;

	float2 texCoordOriginal = FrameBuffer::GetDynamicResolutionAdjustedScreenPosition(input.TexCoord);

	float4 normalOriginal = Src1Tex.Sample(Src0Sampler, GetNormalsTexCoord(texCoordOriginal));

	float4 colorOriginal = Src0Tex.Sample(Src0Sampler, texCoordOriginal);

	float2 texCoordRefracted = GetRefractedTexCoord(input.TexCoord, normalOriginal.xyz);

	float refractedMask = Src1Tex.Sample(Src0Sampler, GetNormalsTexCoord(texCoordRefracted)).w;
	float4 colorRefracted = Src0Tex.Sample(Src0Sampler, texCoordRefracted);
	float4 colorResulting = lerp(colorOriginal, colorRefracted, refractedMask);

	psout.Color.xyz = colorResulting.xyz;
	psout.Color.w = colorResulting.w;

	return psout;
}
#endif
