#ifndef __SHADOW_SAMPLING_DEPENDENCY_HLSL__
#define __SHADOW_SAMPLING_DEPENDENCY_HLSL__

#include "Common/ColorManagement.hlsli"
#include "Common/Math.hlsli"
#include "Common/OrgResources.hlsli"
#include "Common/Random.hlsli"
#include "Common/SharedData.hlsli"

#if defined(TERRAIN_SHADOWS)
#	include "TerrainShadows/TerrainShadows.hlsli"
#endif

#if defined(CLOUD_SHADOWS)
#	include "CloudShadows/CloudShadows.hlsli"
#endif

#if defined(IBL)
#	include "IBL/IBL.hlsli"
#elif defined(SKYLIGHTING)
#	include "Common/Spherical Harmonics/SphericalHarmonics.hlsli"
#endif

#include "Common/DirectionalShadowLightData.hlsli"

#if defined(CS_ORG_BINDLESS) && defined(ORG_HEADER_RESOURCES)
// An ORG pass shader (ORG_HEADER_RESOURCES): the frame's one record is a latch region, an EXTERN_LATCH entry of the shader's resource
// list, read through the same name. Deferred writes it on the CPU, so a pass copies it into its latch.
ORG_RESOURCE(LATCH, DirectionalShadowLightData, DirectionalShadowLight, 98)
static const DirectionalShadowLightData DirectionalShadowLights[1] = { DirectionalShadowLight };
#else
ORG_HEADER_SRV(StructuredBuffer<DirectionalShadowLightData>, DirectionalShadowLights, 98)
#endif

#if defined(VOLUMETRIC_SHADOWS)
#	include "VolumetricShadows/VolumetricShadows.hlsli"
#endif

namespace ShadowSampling
{
	static const float3 LightingSampleNormal = float3(0, 0, 1);
	static const float3 ImageBasedLightingNormal = float3(0, 0, -1);

	bool HasDirectionalShadows()
	{
		return SharedData::HasDirectionalShadows;
	}

	float GetWorldShadow(float3 positionWS, float3 offset)
	{
		if (SharedData::InInterior || SharedData::HideSky || SharedData::InMapMenu)
			return 1.0;

		float worldShadow = 1.0;
#if defined(TERRAIN_SHADOWS)
		worldShadow = TerrainShadows::GetTerrainShadow(positionWS + offset, LinearSampler);
#endif

#if defined(CLOUD_SHADOWS)
		worldShadow *= CloudShadows::GetCloudShadowMult(positionWS, LinearSampler);
#endif

		return worldShadow;
	}

	float Get3DFilteredShadow(float3 positionWS, float3 viewDirection, float2 screenPosition, out float surfaceShadow)
	{
#if defined(EFFECT) && defined(DCLF_BINDLESS)
		// Drawcall Limit Fix: EffectRadius (Community Shaders' BSEffectShader::SetupGeometry hook: the geometry's world bound radius) is the
		// object's placement row's bound (DCLFObjects.hlsli, DCLFWorldBoundRadius), not the pipeline row's
		// permutation block.
		float viewRayLength = min(DCLFWorldBoundRadius(DCLFObjectIndex) * 0.2, 256);
		float3 startPosition = positionWS - viewDirection * viewRayLength;
		float3 endPosition = positionWS + viewDirection * viewRayLength;
#elif defined(EFFECT)
		float viewRayLength = min(Permutation::EffectRadius * 0.2, 256);
		float3 startPosition = positionWS - viewDirection * viewRayLength;
		float3 endPosition = positionWS + viewDirection * viewRayLength;
#elif defined(UNDERWATER)
		float viewRayLength = 128.0;
		float3 startPosition = positionWS;
		float3 endPosition = positionWS - viewDirection * viewRayLength;
#else
		float viewRayLength = 128.0;
		float3 startPosition = positionWS;
		float3 endPosition = positionWS + viewDirection * viewRayLength;
#endif

#if defined(EFFECT)
		float totalRayLength = distance(endPosition, startPosition);
		const float stepSize = 32.0;  // Fixed step size in world units
		uint sampleCount = clamp(uint(totalRayLength / stepSize + 0.5), 1, 4);
#else
		// Water's ray is always 128 units, four 32-unit steps: a constant count unrolls the loop so its lookups overlap.
		const uint sampleCount = 4;
#endif
		float rcpSampleCount = rcp(sampleCount);

		float noise = Random::InterleavedGradientNoise(screenPosition, SharedData::FrameCount);

#if !defined(EFFECT)
		const bool worldShadows = !(SharedData::InInterior || SharedData::HideSky || SharedData::InMapMenu);
		// Cloud shadows are sky-scale and do not change along a ray this short: one lookup at its middle (GetWorldShadow).
		float cloudShadow = 1.0;
#	if defined(CLOUD_SHADOWS)
		if (worldShadows)
			cloudShadow = CloudShadows::GetCloudShadowMult((startPosition + endPosition) * 0.5, LinearSampler);
#	endif

#	if defined(TERRAIN_SHADOWS)
		// Water's 128-unit ray spans about one heightmap texel: one column lookup at its middle serves every step's height.
		TerrainShadows::ShadowColumn terrainColumn = TerrainShadows::GetShadowColumn((startPosition.xy + endPosition.xy) * 0.5 + FrameBuffer::CameraPosAdjust.xy, LinearSampler);
		terrainColumn.lit = terrainColumn.lit || !worldShadows;
#	endif
#endif

		float worldShadow = 0.0;
		for (uint i = 0; i < sampleCount; i++) {
			float t = (float(i) + noise) * rcpSampleCount;
			float3 sampledPositionWS = lerp(endPosition, startPosition, t);
#if defined(EFFECT)
			float worldShadowSample = ShadowSampling::GetWorldShadow(sampledPositionWS, FrameBuffer::CameraPosAdjust.xyz);
#else
			float worldShadowSample = 1.0;
#	if defined(TERRAIN_SHADOWS)
			worldShadowSample = TerrainShadows::GetColumnShadow(terrainColumn, sampledPositionWS.z + FrameBuffer::CameraPosAdjust.z);
#	endif
#endif
			surfaceShadow = worldShadowSample;
			worldShadow += worldShadowSample;
		}
#if !defined(EFFECT)
		worldShadow *= cloudShadow;
		surfaceShadow *= cloudShadow;
#endif

		if (worldShadow == 0.0 && surfaceShadow == 0.0)
			return 0.0;

		worldShadow *= rcpSampleCount;

#if defined(VOLUMETRIC_SHADOWS)
		if (HasDirectionalShadows()) {
			float vsmSurfaceShadow;
			float shadow = VolumetricShadows::GetVSMShadow3D(startPosition, endPosition, noise, sampleCount, vsmSurfaceShadow);
			surfaceShadow *= vsmSurfaceShadow;
			return worldShadow * shadow;
		}
#else
		return worldShadow;
#endif

		return worldShadow;
	}

	float GetLightingShadow(float3 worldPosition, out float detailedShadow)
	{
		if (!HasDirectionalShadows()) {
			detailedShadow = 1.0;
			return 1.0;
		}

#if defined(VOLUMETRIC_SHADOWS)
		float shadow = VolumetricShadows::GetVSMShadow2D(worldPosition, detailedShadow);
		return shadow;
#else
		detailedShadow = 1.0;
		return 1.0;
#endif
	}

	float3 GetRawAmbientLighting()
	{
		return Color::Ambient(max(0, SharedData::GetAmbient(LightingSampleNormal)));
	}

	float3 GetAmbientLighting(float3 positionMS)
	{
		float3 ambientColor = GetRawAmbientLighting();

#if defined(IBL)
		if (SharedData::iblSettings.EnableIBL) {
			ambientColor = ImageBasedLighting::GetDiffuseIBL(ambientColor, ImageBasedLightingNormal, positionMS);
		}
#endif

		return ambientColor;
	}

	float3 GetDirectionalLighting()
	{
		return Color::DirectionalLight(SharedData::DirLightColor.xyz);
	}

	float3 GetSceneLightingColor(float3 positionMS)
	{
		return GetAmbientLighting(positionMS) + GetDirectionalLighting();
	}

	void ExtractLightingWithAmbient(float3 inputColor, float3 ambientColorAmb, out float3 dirColor, out float3 ambientColor)
	{
		float3 dirLightColorDir = GetDirectionalLighting();

		float inputLuma = Color::RGBToLuminance(inputColor);
		float ambientLuma = Color::RGBToLuminance(ambientColorAmb);
		float dirLightLuma = Color::RGBToLuminance(dirLightColorDir);

		float totalLuma = ambientLuma + dirLightLuma;

		if (totalLuma > 0.0 && ambientLuma > 0.0)
			ambientColorAmb *= inputLuma / totalLuma;

		float3 dirLightColorAmb = max(0.0, inputColor - ambientColorAmb);

		dirColor = dirLightColorAmb;
		ambientColor = ambientColorAmb;
	}

	void ExtractLighting(float3 inputColor, float3 positionMS, out float3 dirColor, out float3 ambientColor)
	{
		ExtractLightingWithAmbient(inputColor, GetAmbientLighting(positionMS), dirColor, ambientColor);
	}
}

#endif  // __SHADOW_SAMPLING_DEPENDENCY_HLSL__
