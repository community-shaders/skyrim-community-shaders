#ifndef __RTGI_SHADING_HLSLI__
#define __RTGI_SHADING_HLSLI__

#include "Common/ColorManagement.hlsli"
#include "Common/SharedData.hlsli"
#include "LightLimitFix/Attenuation.hlsli"
#include "RTGI/Gather.hlsli"
#include "RTGI/Scene.hlsli"

#if defined(TERRAIN_SHADOWS)
#	include "TerrainShadows/TerrainShadows.hlsli"
#endif
#if defined(CLOUD_SHADOWS)
#	include "CloudShadows/CloudShadows.hlsli"
#endif
#if defined(PHYSICAL_SKY)
#	include "PhysicalSky/Common.hlsli"
#endif

namespace RTGI
{
	ORG_HEADER_SRV(StructuredBuffer<LightLimitFix::Light>, Lights, 9)
	ORG_HEADER_SRV(TextureCube<float3>, SkyTexture, 10)

	static const float SURFACE_OFFSET = 1.0;    // Where a ray leaves a surface, clear of rounding
	static const float LIGHT_CLEARANCE = 40.0;  // A light's own lamp or flame does not shadow it
	static const float FAR = 1e6;

	float3 SkyColor(float3 direction, float mip)
	{
		return max(0.0, ColorManagement::SceneToLinear(SkyTexture.SampleLevel(LinearClampSampler, direction, mip)));
	}

	// What the air, the clouds and the distant land leave of the sun, as where the game lights the same place
	float3 SunLeft(float3 position)
	{
		float3 left = 1.0;
		if (!HasSky())
			return left;
#if defined(TERRAIN_SHADOWS)
		left *= TerrainShadows::GetTerrainShadow(position, LinearClampSampler);
#endif
#if defined(CLOUD_SHADOWS)
		left *= CloudShadows::GetCloudShadowMult(position - FrameBuffer::CameraPosAdjust.xyz, LinearClampSampler);
#endif
#if defined(PHYSICAL_SKY)
		if (SharedData::physSkyData.enabled)
			left *= PhysSky::SampleDirLightTr(LinearClampSampler) * PhysSky::GetDirlightTransmittance(position, LinearClampSampler, true);
#endif
		return left;
	}

	// The light a surface sends back: the sun and the point lights, shadowed by the ray scene, and what the
	// probes last gathered. One light, picked by its share, has the shadow ray that stands for them all
	float3 ShadeHit(float3 position, float3 normal, float3 albedo, float3 view, uint seed)
	{
		float3 origin = position + normal * SURFACE_OFFSET;
		float3 direct = 0.0;

		float3 sunDirection = normalize(SharedData::DirLightDirection.xyz);
		float3 sun = Color::DirectionalLight(SharedData::DirLightColor.xyz) * saturate(dot(normal, sunDirection));
		if (any(sun > 0.0))
			sun *= SunLeft(position);
		if (any(sun > 0.0)) {
			bool shadowed = false;
			if (SharedData::HasDirectionalShadows)
				shadowed = Blocked(origin, sunDirection, FAR);
			if (!shadowed)
				direct += sun;
		}

		float3 relative = position - FrameBuffer::CameraPosAdjust.xyz;
		float3 total = 0.0;
		float weightSum = 0.0;
		float3 picked = 0.0;
		float pick = HashFloat(seed ^ 0x9E3779B9);
		[loop] for (uint i = 0; i < LightCount; i++)
		{
			LightLimitFix::Light light = Lights[i];
			float3 toLight = light.positionWS.xyz - relative;
			float range2 = dot(toLight, toLight);
			float facing = dot(toLight, normal);
			if (facing <= 0.0 || range2 >= light.radius * light.radius)
				continue;
			float range = max(sqrt(range2), 1e-3);
			float3 contribution = Color::PointLight(light.color) * light.fade * LightLimitFix::GetAttenuation(range, light) * (facing / range);
			float weight = Color::RGBToLuminance(contribution);
			if (!(weight > 0.0))
				continue;
			total += contribution;
			weightSum += weight;
			// What is left of the number after each choice serves the next
			float share = weight / weightSum;
			if (pick < share) {
				picked = toLight;
				pick /= share;
			} else {
				pick = (pick - share) / (1.0 - share);
			}
		}
		if (weightSum > 0.0) {
			float range = length(picked);
			bool shadowed = false;
			if (range > LIGHT_CLEARANCE)
				shadowed = Blocked(origin, picked / range, range - LIGHT_CLEARANCE);
			if (!shadowed)
				direct += total;
		}

		float3 radiance = ColorManagement::SceneToLinear(albedo * direct * Color::BRDFScale);
		if (MultiBounce)
			radiance += min(ColorManagement::SceneToLinear(albedo), 0.9) * GatherIrradiance(position, normal, view);
		return radiance;
	}
}

#endif  // __RTGI_SHADING_HLSLI__
