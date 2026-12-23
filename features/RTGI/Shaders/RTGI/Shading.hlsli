#ifndef __RTGI_SHADING_HLSLI__
#define __RTGI_SHADING_HLSLI__

#include "Common/ColorManagement.hlsli"
#include "Common/SharedData.hlsli"
#include "LightLimitFix/Attenuation.hlsli"
#include "RTGI/Bvh.hlsli"
#include "RTGI/Gather.hlsli"

namespace RTGI
{
	StructuredBuffer<LightLimitFix::Light> Lights : register(t9);
	TextureCube<float3> SkyTexture : register(t10);

	static const float SURFACE_OFFSET = 1.0;    // Where a ray leaves a surface, clear of rounding
	static const float LIGHT_CLEARANCE = 40.0;  // A light's own lamp or flame does not shadow it
	static const float FAR = 1e6;
	static const float3 SNOW_ALBEDO = float3(0.75, 0.78, 0.82);

	float3 SkyColor(float3 direction, float mip)
	{
		return max(0.0, ColorManagement::SceneToLinear(SkyTexture.SampleLevel(LinearClampSampler, direction, mip)));
	}

	// The game sets its ambient light by hand, far above what its sky gives from dusk to dawn. The sky that
	// surfaces reflect is raised to the same level, and never lowered: a bright sunset stays as bright as it looks
	float SkyMatch()
	{
		static const float MAX_MATCH = 32.0;
		static const float MIP_OFFSET = 2.0;  // Eight samples stand for half the sky
		float received = 0.0;
		[unroll] for (uint i = 0; i < 8; i++)
		{
			// Rings that split the cosine-weighted hemisphere evenly
			float height = i < 4 ? 0.866 : 0.5;
			float2 turn;
			sincos((i + (i < 4 ? 0.0 : 0.5)) * Math::HALF_PI, turn.x, turn.y);
			received += Color::RGBToLuminance(SkyColor(float3(turn * sqrt(1.0 - height * height), height), SkyMip + MIP_OFFSET));
		}
		received /= 8.0;
		float wanted = Color::RGBToLuminance(ColorManagement::SceneToLinear(Color::Ambient(max(0.0, SharedData::GetAmbient(float3(0.0, 0.0, 1.0))))));
		return clamp(wanted / max(received, 1e-6), 1.0, MAX_MATCH);
	}

	// What the sky's light is multiplied by before surfaces reflect it
	float SkyGain()
	{
		return SkyScale * (MatchSky ? SkyMatch() : 1.0);
	}

	float3 HitAlbedo(Hit hit, float3 normal)
	{
		float3 albedo = HitColor(hit.instance, hit.primitive, hit.barycentrics);
		if (Instances[hit.instance].flags & INSTANCE_SNOW)
			albedo = lerp(albedo, SNOW_ALBEDO, smoothstep(0.4, 0.7, normal.z));
		return albedo;
	}

	// The light a surface sends back: the sun and the point lights, shadowed by the hierarchy, and what the
	// probes last gathered. One light, picked by its share, has the shadow ray that stands for them all
	float3 ShadeHit(float3 position, float3 normal, float3 albedo, float3 view, uint seed)
	{
		float3 origin = position + normal * SURFACE_OFFSET;
		float3 direct = 0.0;
		Hit shadow;

		float3 sunDirection = normalize(SharedData::DirLightDirection.xyz);
		float3 sun = Color::DirectionalLight(SharedData::DirLightColor.xyz) * saturate(dot(normal, sunDirection));
		if (any(sun > 0.0)) {
			bool shadowed = false;
			if (SharedData::HasDirectionalShadows)
				shadowed = Trace(origin, sunDirection, FAR, true, seed, shadow);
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
				shadowed = Trace(origin, picked / range, range - LIGHT_CLEARANCE, true, seed, shadow);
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
