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

static const uint InteriorCellSampleCount = 4;
static const float3 InteriorCellOffsets[InteriorCellSampleCount] = {
	float3(-3, -1, -2) / 8, float3(3, 1, -2) / 8,
	float3(1, -3, 2) / 8, float3(-1, 3, 2) / 8
};

float4 ReconstructPosition(float2 uv, float depth)
{
	float4 world = mul(CameraViewProjInverse, float4(2 * uv.x - 1, 1 - 2 * uv.y, depth, 1));
	return world * rcp(world.w);
}

// Interior cells are dark unless the sun reaches the point through an open mapped window.
float SunVisibility(float3 positionWS, float shadowMapDepth)
{
	bool lit = !SharedData::InInterior;
	if (EndSplitDistances.z >= shadowMapDepth) {
		uint cascade = ShadowMapCount >= 3.0f && shadowMapDepth > EndSplitDistances.y ? 2 : shadowMapDepth > EndSplitDistances.x ? 1 :
		                                                                                                                           0;
		float3 positionLS = mul(transpose(ShadowMapProj[cascade]), float4(positionWS, 1)).xyz;
		[branch] if (SharedData::InInterior)
		{
			lit = WindowShadow::Visibility(cascade, positionLS, false) != 0;
		}
		[branch] if (lit)
		{
			float receiver = positionLS.z - (cascade == 0 ? 0.01f : 0.0f);
			lit = ShadowmapTex.SampleLevel(ShadowmapSampler, float3(positionLS.xy, cascade), 0) >= receiver;
			if (EnableShadowCasting < 0.5)
				lit = lit && ShadowmapVLTex.SampleLevel(ShadowmapVLSampler, float3(positionLS.xy, cascade), 0) >= receiver;
		}
	}
	return lit;
}

// Window shafts are narrower than a froxel, so interior cells average several jittered samples.
float InteriorSunCoverage(float3 cellCenter, float3 cellSize)
{
	float coverage = 0;
	[unroll] for (uint i = 0; i < InteriorCellSampleCount; ++i)
	{
		float3 sampleUV = cellCenter + InteriorCellOffsets[i] * cellSize;
		float depth = InverseRepartitionTex.SampleLevel(InverseRepartitionSampler, saturate(sampleUV.z), 0);
		coverage += SunVisibility(ReconstructPosition(saturate(sampleUV.xy), depth).xyz, depth);
	}
	return coverage / InteriorCellSampleCount;
}

[numthreads(32, 32, 1)] void main(uint3 dispatchID : SV_DispatchThreadID) {
	const float3 StepCoefficients[] = {
		{ 0, 0, 0 },
		{ 0, 0, 0.001 },
		{ 0, 0.001, 0 },
		{ 0, 0.001, 0.001 },
		{ 0.001, 0, 0 },
		{ 0.001, 0, 0.001 },
		{ 0.001, 0.001, 0 },
		{ 0.001, 0.001, 0.001 }
	};

	float3 cellSize = rcp(TextureDimensions.xyz);
	float3 normalizedCoordinates = float3(dispatchID.xy + 0.5, dispatchID.z - 1.0) * cellSize;
	float3 depthUv = normalizedCoordinates + StepCoefficients[IterationIndex];
	float depth = InverseRepartitionTex.SampleLevel(InverseRepartitionSampler, depthUv.z, 0);
	float4 positionWS = ReconstructPosition(depthUv.xy, depth);
	float shadowContribution;
	[branch] if (SharedData::InInterior && SharedData::HasDirectionalShadows)
	{
		shadowContribution = InteriorSunCoverage(normalizedCoordinates, cellSize);
		[branch] if (shadowContribution == 0.0)
		{
			DensityRW[dispatchID.xyz] = 0.0;
			return;
		}
	}
	else
	{
		float4 positionCSShifted = mul(CameraViewProj, positionWS);
		shadowContribution = SunVisibility(positionWS.xyz, positionCSShifted.z * rcp(positionCSShifted.w));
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
