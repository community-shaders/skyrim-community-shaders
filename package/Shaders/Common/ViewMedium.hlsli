#ifndef COMMON_VIEW_MEDIUM_HLSLI
#define COMMON_VIEW_MEDIUM_HLSLI

#include "Common/ViewAtmosphere.hlsli"

#ifdef PHYSICAL_SKY
#	include "PhysicalSky/Common.hlsli"
#endif

#ifdef MEDIUM_COMPOSITE
// The composite's ORG build reads it by its handle (ViewAtmosphere/Composite.cs.hlsl).
ORG_HEADER_SRV(Texture2D<float4>, TexMediumCloudDepth, 41)
#elif defined(DCLF_BINDLESS)
// DCLF's pixel object rows hold t116, so its draws read the cloud depth at t105.
Texture2D<float4> TexMediumCloudDepth : register(t105);
#elif defined(CS_ORG_BINDLESS) && defined(ORG_HEADER_RESOURCES)
// An ORG engine draw family reads it by the handle its includer declares (Common/PhysicalSkyOrgHandles.hlsli).
ORG_HEADER_SRV(Texture2D<float4>, TexMediumCloudDepth, 116)
#else
Texture2D<float4> TexMediumCloudDepth : register(t116);
#endif

namespace ViewMedium
{
	ViewAtmosphere::Medium SampleHeightMedium(float3 position, float2 screenUV, SamplerState samplerState)
	{
		if (ViewAtmosphere::Enabled()) {
			const float4 clip = mul(FrameBuffer::CameraViewProjUnjittered, float4(position, 1));
			const float2 volumeUv = clip.xy / max(clip.w, 1e-6) * float2(0.5, -0.5) + 0.5;
			return ViewAtmosphere::Sample(volumeUv, length(position), samplerState);
		}
		ViewAtmosphere::Medium result = ViewAtmosphere::Identity();
#ifdef EXP_HEIGHT_FOG
		if (SharedData::exponentialHeightFogSettings.enabled && dot(position, position) > 1e-8) {
			const float4 fog = ExponentialHeightFog::GetExponentialHeightFog(position, FrameBuffer::CameraPosAdjust.xyz, 0.0.xxx);
			result.luminance = ColorManagement::SceneToLinear(fog.rgb) * fog.a;
			result.transmittance = 1.0 - fog.a;
		}
#endif
		return result;
	}

	/**
	 * @brief The view's fog and atmosphere in front of position, with the main view's clouds in front of it.
	 * @param fullCloudRay Take the clouds along the whole ray, as for a backdrop.
	 * @param cloudFadeShare 0 fades a cloud in over the 40 m past its depth. Above 0, over this share of the cloud's
	 * distance, centred on its depth: the cloud depth texture is low resolution, and a short fade traces its blocks
	 * across anything that rises into the cloud.
	 */
	ViewAtmosphere::Medium SampleViewMedium(float3 position, float2 screenUV, SamplerState samplerState, bool fullCloudRay, float cloudFadeShare)
	{
		if (fullCloudRay && ViewAtmosphere::Enabled())
			position = normalize(position) * ViewAtmosphere::Data[0].grids[2].depth.y;
		ViewAtmosphere::Medium medium = SampleHeightMedium(position, screenUV, samplerState);

#ifdef PHYSICAL_SKY
		// One compare: after an `||` of the two flags AMD's RDNA2 compiler takes `enabled` for false in the rest of the shader.
		if (min(uint(SharedData::physSkyData.enabled), uint(SharedData::physSkyData.enableVolumetricClouds)) == 0u)
			return medium;
		// In render-rectangle pixels, clamped inside it, then over the screen: the cloud targets are the screen's size, BufferDim.
		const float2 render = SharedData::BufferDim.xy * FrameBuffer::DynamicResolutionParams1.xy;
		const float2 maximum = max(floor(render) - 0.5, 0.5);
		const float2 sampleUv = clamp(screenUV * render, 0.5, maximum) / SharedData::BufferDim.xy;
		const float4 metadata = TexMediumCloudDepth.SampleLevel(samplerState, sampleUv, 0);
		const float cloudDistance = metadata.x * 1000.0 / GAME_UNIT_TO_M;
		const float distance = length(position);
		float visibility = 1.0;
		if (!fullCloudRay)
			visibility = cloudFadeShare > 0.0 ? saturate(0.5 + (distance - cloudDistance) / max(cloudFadeShare * cloudDistance, 1e-3)) :
			                                    saturate((distance - cloudDistance) * GAME_UNIT_TO_M * 0.025);
		const float4 cloud = PhysSky::TexVolLum.SampleLevel(samplerState, sampleUv, 0);
		precise float cloudT = (1.0 - visibility) + visibility * PhysSky::TexVolTr.SampleLevel(samplerState, sampleUv, 0);
		if (cloudT >= 1.0)
			return medium;
		const float3 cloudL = cloud.rgb * visibility;
		const ViewAtmosphere::Medium front = SampleHeightMedium(position * (min(cloudDistance, distance) / max(distance, 1e-6)), screenUV, samplerState);
		medium.luminance = lerp(front.luminance, medium.luminance, cloudT) + front.transmittance * cloudL;
		medium.transmittance *= cloudT;
#endif
		return medium;
	}

	ViewAtmosphere::Medium SampleViewMedium(float3 position, float2 screenUV, SamplerState samplerState, bool fullCloudRay)
	{
		return SampleViewMedium(position, screenUV, samplerState, fullCloudRay, 0.0);
	}

	ViewAtmosphere::Medium SampleViewMedium(float3 position, float2 screenUV, SamplerState samplerState)
	{
		return SampleViewMedium(position, screenUV, samplerState, false, 0.0);
	}

	float3 CompositeViewMedium(float3 color, float3 position, float2 screenUV, SamplerState samplerState, bool fullCloudRay)
	{
		const ViewAtmosphere::Medium medium = SampleViewMedium(position, screenUV, samplerState, fullCloudRay);
		float3 luminance = medium.luminance;
#if defined(PHYSICAL_SKY) && defined(MEDIUM_COMPOSITE)
		if (SharedData::physSkyData.lightningColorIntensity.w > 0.0) {
			const float2 uv = FrameBuffer::GetDynamicResolutionAdjustedScreenPosition(screenUV);
			const float4 channel = PhysSky::TexLightningChannels.SampleLevel(samplerState, uv, 0);
			const float distance = channel.a * 1000.0 / GAME_UNIT_TO_M;
			if (distance > 0.0 && (fullCloudRay || distance < length(position)))
				luminance += channel.rgb * SampleHeightMedium(normalize(position) * distance, screenUV, samplerState).transmittance;
		}
#endif
		return ColorManagement::SceneColor::ScaleAndAddLinear(color, medium.transmittance, luminance);
	}
}

#endif
