#ifndef COMMON_VIEW_MEDIUM_HLSLI
#define COMMON_VIEW_MEDIUM_HLSLI

#include "Common/ViewAtmosphere.hlsli"

#ifdef PHYSICAL_SKY
#	include "PhysicalSky/Common.hlsli"
#endif

#ifdef MEDIUM_COMPOSITE
Texture2D<float4> TexMediumCloudDepth : register(t41);
#else
Texture2D<float4> TexMediumCloudDepth : register(t116);
#endif

namespace ViewMedium
{
	ViewAtmosphere::Medium SampleHeightMedium(float3 position, float2 screenUV, SamplerState samplerState)
	{
		ViewAtmosphere::Medium result = ViewAtmosphere::Identity();
		if (ViewAtmosphere::Enabled()) {
			const float4 clip = mul(FrameBuffer::CameraViewProjUnjittered, float4(position, 1));
			const float2 volumeUv = clip.xy / max(clip.w, 1e-6) * float2(0.5, -0.5) + 0.5;
			result = ViewAtmosphere::Sample(volumeUv, length(position), samplerState);
		}
#ifdef EXP_HEIGHT_FOG
		else if (SharedData::exponentialHeightFogSettings.enabled && dot(position, position) > 1e-8) {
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
		if (!SharedData::physSkyData.enabled || !SharedData::physSkyData.enableVolumetricClouds)
			return medium;
		const float2 uv = FrameBuffer::GetDynamicResolutionAdjustedScreenPosition(screenUV);
		uint2 dimensions;
		TexMediumCloudDepth.GetDimensions(dimensions.x, dimensions.y);
		const float2 maximum = max(floor(float2(dimensions) * FrameBuffer::DynamicResolutionParams1.xy) - 0.5, 0.5);
		const float2 sampleUv = clamp(uv * float2(dimensions), 0.5, maximum) / float2(dimensions);
		const float4 metadata = TexMediumCloudDepth.SampleLevel(samplerState, sampleUv, 0);
		const float cloudDistance = metadata.x * 1000.0 / GAME_UNIT_TO_M;
		const float distance = length(position);
		float visibility = 1.0;
		if (!fullCloudRay)
			visibility = cloudFadeShare > 0.0 ? saturate(0.5 + (distance - cloudDistance) / max(cloudFadeShare * cloudDistance, 1e-3)) :
			                                    saturate((distance - cloudDistance) * GAME_UNIT_TO_M * 0.025);
		[branch] if (visibility <= 0.0)
			return medium;
		const float4 cloud = PhysSky::TexVolLum.SampleLevel(samplerState, sampleUv, 0);
		const float cloudT = 1.0 + visibility * (PhysSky::TexVolTr.SampleLevel(samplerState, sampleUv, 0) - 1.0);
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
			const float4 channel = PhysSky::TexLightningChannels.SampleLevel(samplerState, FrameBuffer::GetDynamicResolutionAdjustedScreenPosition(screenUV), 0);
			const float distance = channel.a * 1000.0 / GAME_UNIT_TO_M;
			if (distance > 0.0 && (fullCloudRay || distance < length(position)))
				luminance += channel.rgb * SampleHeightMedium(normalize(position) * distance, screenUV, samplerState).transmittance;
		}
#endif
		return ColorManagement::SceneColor::ScaleAndAddLinear(color, medium.transmittance, luminance);
	}
}

#endif
