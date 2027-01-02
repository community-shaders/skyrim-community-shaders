#ifndef CLOUD_SHADOWS_HLSLI
#define CLOUD_SHADOWS_HLSLI

#include "Common/Game.hlsli"
#include "Common/OrgResources.hlsli"

namespace CloudShadows
{
	// The occlusion cubemap, or in Physical Sky's and the view atmosphere's passes the last cloud layer
	ORG_HEADER_SRV(TextureCube<float>, CloudShadowsTexture, 25)
#if defined(CLOUDS)
	// Cloud occlusion of the layers drawn up to the current one, for cloud self shadowing
	ORG_HEADER_SRV(TextureCube<float>, CloudSelfShadowTexture, 26)
#endif

	const static float CloudHeight = (2e3f / GAME_UNIT_TO_M);
	const static float PlanetRadius = (6371e3f / GAME_UNIT_TO_M);
	const static float RcpHPlusR = (1.0 / (CloudHeight + PlanetRadius));

	float IntersectCloudDist(float3 rel_pos, float3 dir)
	{
		float r = PlanetRadius;
		float3 p = (rel_pos + float3(0, 0, r)) * RcpHPlusR;
		float dotprod = dot(p, dir);
		float lengthsqr = dot(p, p);
		if (lengthsqr > 1.0)
			return -1.0;

		return (-dotprod + sqrt(dotprod * dotprod - lengthsqr + 1.0)) * (r + CloudHeight);
	}

	float3 GetCloudShadowSampleDir(float3 rel_pos, float3 eye_to_sun)
	{
		float r = PlanetRadius;
		float3 p = (rel_pos + float3(0, 0, r)) * RcpHPlusR;
		float dotprod = dot(p, eye_to_sun);
		float t = -dotprod + sqrt(dotprod * dotprod - dot(p, p) + 1);
		float3 v = (p + eye_to_sun * t) * (r + CloudHeight) - float3(0, 0, r);
		return v;
	}

	float GetCloudShadowMult(float3 worldPosition, SamplerState textureSampler)
	{
		float3 cloudSampleDir = GetCloudShadowSampleDir(worldPosition, SharedData::DirLightDirection.xyz).xyz;
		float cloudCubeSample = CloudShadowsTexture.SampleLevel(textureSampler, cloudSampleDir, 0).x;
		return saturate(1.0 - cloudCubeSample * SharedData::cloudShadowsSettings.Opacity);
	}

	/** @brief The occlusion cubemap toward a direction. No cloud while it holds another sky's, since only drawn reflections refresh it. */
	float SampleOcclusion(SamplerState textureSampler, float3 direction)
	{
		return CloudShadowsTexture.SampleLevel(textureSampler, direction, 0).x * SharedData::cloudShadowsSettings.OcclusionCurrent;
	}

	/** @brief GetCloudShadowMult for the readers of the occlusion cubemap. */
	float GetOcclusionShadowMult(float3 worldPosition, SamplerState textureSampler)
	{
		float3 cloudSampleDir = GetCloudShadowSampleDir(worldPosition, SharedData::DirLightDirection.xyz).xyz;
		return saturate(1.0 - SampleOcclusion(textureSampler, cloudSampleDir) * SharedData::cloudShadowsSettings.Opacity);
	}
}

#endif
