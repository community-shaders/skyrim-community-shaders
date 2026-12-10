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
SamplerState sourceSampler : register(s0);
SamplerState SAOSampler : register(s1);
SamplerState depthSampler : register(s2);
SamplerState NormalsSSRMaskSampler : register(s3);
SamplerState SSRSourceSampler : register(s6);

Texture2D<float4> sourceTex : register(t0);
Texture2D<float4> SAOTex : register(t1);
Texture2D<float4> depthTex : register(t2);
Texture2D<float4> NormalsSSRMaskTex : register(t3);
Texture2D<float4> SSRSourceTex : register(t6);

// Mirrors the vanilla constant layout. The snow specular and sparkle terms (EyePosition.w and the Sparkles
// parameters) are not read: CS forces bEnableImprovedSnow off and strips the Lighting SNOW permutation, so
// nothing writes the snow specular/alpha target this pass used to composite.
cbuffer PerGeometry : register(b2)
{
	float4 FogParam : packoffset(c0);
	float4 FogNearColor : packoffset(c1);
	float4 FogFarColor : packoffset(c2);
	float4 CameraNearFar : packoffset(c3);
	float4 LightDirection : packoffset(c4);
	float4 EyePosition : packoffset(c5);          // bEnableImprovedSnow in w
	float4 SparklesParameters1 : packoffset(c6);  // fSparklesIntensity in x, fSpecularSparklesIntensity in y, fSparklesSpecularPower in z, fSparklesDensity or fSparklesDensity - 0.5 if bUsePrecomputedNoise in w
	float4 SparklesParameters2 : packoffset(c7);  // fSparklesSize or fSparklesSize + 1 if bUsePrecomputedNoise in x, fNonSpecularSparklesIntensity in y, bToggleSparkles in z, bSparklesOnly in w
	float4 SparklesParameters3 : packoffset(c8);  // bDeactivateAOOnSnow in x, fSparklesMaxDistance in y, bUsePrecomputedNoise in z
	float4 SparklesParameters4 : packoffset(c9);  // fShadowSparkleIntensity in x, fSnowSparklesColorR in y, fSnowSparklesColorG in z, fSnowSparklesColorB in w
	float4 SSRParams : packoffset(c10);
};

#	if defined(IBL)
#		include "IBL/IBL.hlsli"
#	endif

#	if defined(EXP_HEIGHT_FOG) && defined(APPLY_FOG)
SamplerState SampColorSampler : register(s9);
#		include "ExponentialHeightFog/ExponentialHeightFog.hlsli"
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
#		if defined(IBL) || defined(EXP_HEIGHT_FOG)
		float2 monoUV = input.TexCoord.xy;
		float4 positionWS = float4(2 * float2(monoUV.x, -monoUV.y + 1) - 1, depth, 1);
		positionWS = mul(FrameBuffer::CameraViewProjInverse, positionWS);
		positionWS.xyz = positionWS.xyz / positionWS.w;
#		endif
#		if defined(IBL)
		if (SharedData::iblSettings.EnableIBL) {
			fogColor = ImageBasedLighting::GetFogIBLColor(fogColor, positionWS.xyz);
		}
#		endif
#		if defined(EXP_HEIGHT_FOG)
		bool exponentialHeightFogEnabled = SharedData::exponentialHeightFogSettings.enabled;
		float4 exponentialHeightFog = (float4)0;
		if (exponentialHeightFogEnabled) {
#			if defined(HORIZON_FIX)
			// The HorizonFix plugin's far water meets the sky at its own horizon, far beyond the far
			// plane, so the sky is fogged out to that distance to match the water it sits on.
			if (!isGeometryDepth) {
				float skyRayLength = length(positionWS.xyz);
				positionWS.xyz *= max(skyRayLength, SharedData::horizonFixSettings.farWaterDistance) / max(skyRayLength, 1e-4);
			}
#			endif
			float4 fogScreenPosition = float4(monoUV * SharedData::BufferDim.xy, depth, 1.0f);
			exponentialHeightFog = ExponentialHeightFog::GetExponentialHeightFog(positionWS.xyz, FrameBuffer::CameraPosAdjust.xyz, fogColor, fogScreenPosition);
		}
		if (isGeometryDepth || exponentialHeightFogEnabled) {
			float fogFade = exponentialHeightFogEnabled ? ExponentialHeightFog::GetVanillaFogFade(FogNearColor.w) : FogNearColor.w;
			float3 fogSource = exponentialHeightFogEnabled && !isGeometryDepth ? composedColor.xyz : fogFade * composedColor.xyz;
			// Vanilla fog only ever applies to geometry; sky pixels take height fog alone.
			if (exponentialHeightFogEnabled && isGeometryDepth && !ExponentialHeightFog::ShouldDisableVanillaFog()) {
				// Apply vanilla fog first, then exp fog on top
				composedColor.xyz = lerp(fogSource, fogFade * fogColor, fogFactor);
				composedColor.xyz = lerp(composedColor.xyz, fogFade * exponentialHeightFog.xyz, exponentialHeightFog.w);
			} else if (exponentialHeightFogEnabled) {
				// Disable vanilla fog, only apply exp height fog
				composedColor.xyz = lerp(fogSource, fogFade * exponentialHeightFog.xyz, exponentialHeightFog.w);
			} else {
				composedColor.xyz = lerp(fogSource, fogFade * fogColor, fogFactor);
			}
		}
#		else
		if (isGeometryDepth) {
			composedColor.xyz = FogNearColor.w * lerp(composedColor.xyz, fogColor, fogFactor);
		}
#		endif
		composedColor.xyz = PreExposure::Encode(composedColor.xyz);
	}
#	endif

	psout.Color = composedColor;

	return psout;
}
#endif
