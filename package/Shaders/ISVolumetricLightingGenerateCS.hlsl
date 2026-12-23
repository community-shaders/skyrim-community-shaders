#include "Common/Math.hlsli"
#include "Common/Random.hlsli"

#if defined(CSHADER)
SamplerState ShadowmapSampler : register(s0);
SamplerState ShadowmapVLSampler : register(s1);
SamplerState InverseRepartitionSampler : register(s2);
SamplerState NoiseSampler : register(s3);

Texture2DArray<float> ShadowmapTex : register(t0);
Texture2DArray<float> ShadowmapVLTex : register(t1);
Texture1D<float> InverseRepartitionTex : register(t2);
Texture3D<float> NoiseTex : register(t3);

RWTexture3D<float> DensityRW : register(u0);

#	define LinearSampler ShadowmapSampler

#	include "Common/Framebuffer.hlsli"
#	include "Common/SharedData.hlsli"

#	include "Common/ShadowSampling.hlsli"
#	include "Common/WindowShadow.hlsli"

#	if defined(PHYSICAL_SKY)
#		include "PhysicalSky/Common.hlsli"
#	endif

#	if defined(EXP_HEIGHT_FOG)
#		define SampColorSampler ShadowmapSampler
#		include "ExponentialHeightFog/ExponentialHeightFog.hlsli"
#	endif

cbuffer PerTechnique : register(b0)
{
	row_major float4x4 CameraViewProj : packoffset(c0);
	row_major float4x4 CameraViewProjInverse : packoffset(c4);
	float4x3 ShadowMapProj[3] : packoffset(c8);
	float3 EndSplitDistances : packoffset(c17.x);
	float ShadowMapCount : packoffset(c17.w);
	float EnableShadowCasting : packoffset(c18);
	float3 DirLightDirection : packoffset(c19);
	float3 TextureDimensions : packoffset(c20);
	float3 WindInput : packoffset(c21);
	float InverseDensityScale : packoffset(c21.w);
	float3 PosAdjust : packoffset(c22);
	float IterationIndex : packoffset(c22.w);
	float PhaseContribution : packoffset(c23.x);
	float PhaseScattering : packoffset(c23.y);
	float DensityContribution : packoffset(c23.z);
}

// Shadow tests per depth slice, a single one shows the slices as moire in light shafts
static const uint SliceSamples = 2;
// Distance over which VL fades in, so light shafts don't clip with the camera
static const float NearFadeDistance = 256.0;

/** @brief Per-column offset inside a slice, a fixed 3x3 magic square that the VL blur averages out without flicker. */
float GetSliceJitter(uint2 column)
{
	return ((column.x + column.y) % 3 * 3 + (column.x + 2 * column.y) % 3 + 0.5) / 9.0;
}

/** @brief Camera-relative world position of a point on the screen at the given device depth. */
float3 GetPositionWS(float2 uv, float depth)
{
	float4 positionWS = mul(CameraViewProjInverse, float4(2 * uv.x - 1, 1 - 2 * uv.y, depth, 1));
	return positionWS.xyz * rcp(positionWS.w);
}

/** @brief Whether the sun reaches a camera-relative world position, from the shadow cascades and window panes. */
bool IsSunlit(float3 positionWS, float shadowMapDepth)
{
	bool noShadow = !SharedData::InInterior;
	if (EndSplitDistances.z >= shadowMapDepth) {
		uint cascadeIndex = ShadowMapCount >= 3.0f && shadowMapDepth > EndSplitDistances.y ? 2 : shadowMapDepth > EndSplitDistances.x ? 1 :
		                                                                                                                                0;
		float shadowMapThreshold = cascadeIndex == 0 ? 0.01f : 0.0f;
		float4x3 lightProjectionMatrix = ShadowMapProj[cascadeIndex];

		float3 positionLS = mul(transpose(lightProjectionMatrix), float4(positionWS, 1)).xyz;
		float shadowMapValue = ShadowmapTex.SampleLevel(ShadowmapSampler, float3(positionLS.xy, cascadeIndex), 0);
		noShadow = shadowMapValue >= positionLS.z - shadowMapThreshold;

		[branch] if (noShadow && EnableShadowCasting < 0.5)
		{
			float shadowMapVLValue = ShadowmapVLTex.SampleLevel(ShadowmapVLSampler, float3(positionLS.xy, cascadeIndex), 0);
			noShadow = noShadow & shadowMapVLValue >= positionLS.z - shadowMapThreshold;
		}

		// Interior Sun clips casters sunward of a window pane, so only air past the pane may be lit
		[branch] if (noShadow && SharedData::InInterior && WindowShadow::AnyActive())
			noShadow = noShadow & WindowShadow::ActiveVisibility(cascadeIndex, positionLS, false) > 0;
	}

	return noShadow;
}

[numthreads(32, 32, 1)] void main(uint3 dispatchID : SV_DispatchThreadID) {
	// The game's IterationIndex offsets are left out: they shift the whole volume every frame, which makes light shafts wobble
	float3 depthUv = float3(dispatchID.xy + 0.5, dispatchID.z - 1.0) * rcp(TextureDimensions.xyz);
	float3 positionWS = GetPositionWS(depthUv.xy, InverseRepartitionTex.SampleLevel(InverseRepartitionSampler, depthUv.z, 0));

	float jitter = GetSliceJitter(dispatchID.xy);
	float shadowContribution = 0;
	for (uint i = 0; i < SliceSamples; i++) {
		float sliceOffset = (i + jitter) / SliceSamples - 0.5;
		float sampleDepth = InverseRepartitionTex.SampleLevel(InverseRepartitionSampler, depthUv.z + sliceOffset / TextureDimensions.z, 0);
		float3 samplePositionWS = GetPositionWS(depthUv.xy, sampleDepth);
		shadowContribution += IsSunlit(samplePositionWS, sampleDepth) * smoothstep(0, NearFadeDistance, length(samplePositionWS));
	}
	shadowContribution /= SliceSamples;

	// Air in shadow stays black, so skip the remaining lookups
	[branch] if (shadowContribution <= 0)
	{
		DensityRW[dispatchID.xyz] = 0;
		return;
	}

	float3 noiseUv = 0.0125 * (InverseDensityScale * (positionWS.xyz + WindInput));
	float noise = NoiseTex.SampleLevel(NoiseSampler, noiseUv, 0);
	float densityFactor = noise * (1 - 0.75 * smoothstep(0, 1, saturate(2 * positionWS.z / 300)));
	float densityContribution = lerp(1, densityFactor, DensityContribution);

	float LdotN = dot(normalize(-positionWS.xyz), DirLightDirection);
	float phaseFactor = (1 - PhaseScattering * PhaseScattering) * rcp(4 * Math::PI * (1 - LdotN * PhaseScattering));
	float phaseContribution = lerp(1, phaseFactor, PhaseContribution);

#	if defined(TERRAIN_SHADOWS) || defined(CLOUD_SHADOWS)
	shadowContribution *= sqrt(ShadowSampling::GetWorldShadow(positionWS.xyz, PosAdjust));
#	endif

#	if defined(EXP_HEIGHT_FOG)
	if (SharedData::exponentialHeightFogSettings.enabled)
		shadowContribution *= ExponentialHeightFog::GetSunlightFogAttenuation(positionWS.xyz, PosAdjust);
#	endif

#	if defined(PHYSICAL_SKY)
	if (SharedData::physSkyData.enabled)
		shadowContribution *= PhysSky::GetDirlightTransmittance(positionWS.xyz + PosAdjust, ShadowmapSampler, true).x;
#	endif

	float vl = shadowContribution * densityContribution * phaseContribution;

	DensityRW[dispatchID.xyz] = vl;
}
#endif
