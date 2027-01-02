// Drawn by EnginePorts/ImageSpace, with the FrameBuffer the engine's draw had bound. The list is the same in every permutation. The fog is
// vanilla's, coloured by Image Based Lighting: Exponential Height Fog and Physical Sky draw theirs in ViewAtmosphere's composite.
// SharedData.hlsli declares the UNREAD depth.
#define ORG_SHARED_CONSTANTS
#define ORG_HEADER_RESOURCES
#define ORG_SHARED_FRAMEBUFFER_AT PerGeometryAt
#include "Common/OrgEngineConstants.hlsli"
#include "Common/OrgResources.hlsli"
#define ISSAOCOMPOSITE_ORG_RESOURCES(X)                \
	X(SHARED, ConstantBuffer, Shared, 0)               \
	X(SRV, Texture2D<float4>, sourceTex, 0)            \
	X(SRV, Texture2D<float4>, SAOTex, 1)               \
	X(SRV, Texture2D<float4>, depthTex, 2)             \
	X(SRV, Texture2D<float4>, NormalsSSRMaskTex, 3)    \
	X(SRV, Texture2D<float4>, SSRSourceTex, 4)         \
	X(SAMPLER, SamplerState, sourceSampler, 0)         \
	X(SAMPLER, SamplerState, SAOSampler, 1)            \
	X(SAMPLER, SamplerState, depthSampler, 2)          \
	X(SAMPLER, SamplerState, NormalsSSRMaskSampler, 3) \
	X(SAMPLER, SamplerState, SSRSourceSampler, 4)      \
	X(EXTERN, Texture2D<sh2>, EnvIBLTexture, 76)       \
	X(EXTERN, Texture2D<sh2>, SkyIBLTexture, 77)       \
	X(UNREAD, Texture2D<float4>, DepthTexture, 17)     \
	X(LATCH, OrgEngineConstantsAt, PerGeometryAt, 2)
ORG_PUSH_BLOCK(ISSAOCOMPOSITE_ORG_RESOURCES(ORG_HANDLE))
ISSAOCOMPOSITE_ORG_RESOURCES(ORG_RESOURCE)

#include "Common/ColorManagement.hlsli"
#include "Common/DummyVSTexCoord.hlsl"
#include "Common/FrameBuffer.hlsli"
#include "Common/PreExposure.hlsli"
#include "Common/SharedData.hlsli"

typedef VS_OUTPUT PS_INPUT;

struct PS_OUTPUT
{
	float4 Color: SV_Target0;
};

#if defined(PSHADER)
static float4 FogParam = OrgEngineRow(PerGeometryAt, 0);
static float4 FogNearColor = OrgEngineRow(PerGeometryAt, 1);
static float4 FogFarColor = OrgEngineRow(PerGeometryAt, 2);
static float4 CameraNearFar = OrgEngineRow(PerGeometryAt, 3);
static float4 SSRParams = OrgEngineRow(PerGeometryAt, 4);

#	if defined(IBL)
#		include "IBL/IBL.hlsli"
#	endif

PS_OUTPUT main(PS_INPUT input)
{
	PS_OUTPUT psout;

	float2 screenPosition = FrameBuffer::GetDynamicResolutionAdjustedScreenPosition(input.TexCoord);
	float ao = SAOTex.Sample(SAOSampler, screenPosition).x;
	float4 sourceColor = sourceTex.SampleLevel(sourceSampler, screenPosition, 0);

	float4 composedColor = sourceColor;

	if (0.5 < SSRParams.z) {
		float2 ssrMask = NormalsSSRMaskTex.SampleLevel(NormalsSSRMaskSampler, screenPosition, 0).zw;
		float4 ssr = SSRSourceTex.Sample(SSRSourceSampler, screenPosition);

		float3 ssrInput = 0;
		if (1e-5 >= ssrMask.x && 1e-5 < ssrMask.y) {
			ssrInput = min(SSRParams.y * sourceColor.xyz, max(0, SSRParams.x * (ssr.xyz * ssr.w)));
		}
		composedColor.xyz += ssrInput;
	}

#	if defined(APPLY_SAO)
	composedColor.xyz *= ao;
#		if !defined(ENABLE_LL)
	composedColor.xyz = abs(composedColor.xyz);
#		endif
#	endif

#	if defined(APPLY_FOG)
	float depth = depthTex.SampleLevel(depthSampler, screenPosition, 0).x;
	static const float GeometryDepthMax = 1.0f - EPSILON_DIVISION;
	bool isGeometryDepth = depth < GeometryDepthMax;

	if (!SharedData::PostWaterComposite) {
		// Fog colours are linear radiance, matching the forward Lighting path which fogs before encoding.
		composedColor.xyz = PreExposure::Decode(composedColor.xyz);
		float fogDistanceFactor = (2 * CameraNearFar.x * CameraNearFar.y) / ((CameraNearFar.y + CameraNearFar.x) - (2 * (1.01 * depth - 0.01) - 1) * (CameraNearFar.y - CameraNearFar.x));
		float fogFactor = min(FogParam.w, pow(saturate(fogDistanceFactor * FogParam.y - FogParam.x), FogParam.z));
		// The engine writes these constants straight into the buffer, bypassing any C++ conversion hook.
		float3 fogColor = lerp(ColorManagement::SRGBToWorking(FogNearColor.xyz), ColorManagement::SRGBToWorking(FogFarColor.xyz), fogFactor);
#		if defined(IBL)
		if (SharedData::iblSettings.EnableIBL) {
			float4 positionWS = mul(FrameBuffer::CameraViewProjInverse, float4(2 * float2(input.TexCoord.x, 1 - input.TexCoord.y) - 1, depth, 1));
			fogColor = ImageBasedLighting::GetFogIBLColor(fogColor, positionWS.xyz / positionWS.w);
		}
#		endif
		if (isGeometryDepth) {
			composedColor.xyz = FogNearColor.w * lerp(composedColor.xyz, fogColor, fogFactor);
		}
		composedColor.xyz = PreExposure::Encode(composedColor.xyz);
	}
#	endif

	psout.Color = composedColor;

	return psout;
}
#endif
