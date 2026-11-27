#define COMPUTESHADER
#define PS_SKY_SAMPLERS
#define MEDIUM_COMPOSITE
SamplerState SampColorSampler : register(s0);
#include "Common/SharedData.hlsli"
#ifdef PHYSICAL_SKY
#	include "PhysicalSky/Common.hlsli"
#endif
#ifdef EXP_HEIGHT_FOG
#	include "ExponentialHeightFog/ExponentialHeightFog.hlsli"
#endif
#include "Common/ViewMedium.hlsli"
#if defined(ATMOSPHERIC_OPTICS) && defined(PHYSICAL_SKY)
#	include "AtmosphericOptics/AtmosphericOptics.hlsli"
#endif

Texture2D<float> TexMediumDepth : register(t40);
RWTexture2D<float4> MainRW : register(u0);

[numthreads(8, 8, 1)] void main(uint2 pixel : SV_DispatchThreadID) {
	uint2 size;
	MainRW.GetDimensions(size.x, size.y);
	const uint2 activeSize = uint2(clamp(float2(size) * FrameBuffer::DynamicResolutionParams1.xy, 1.0, float2(size)));
	if (any(pixel >= activeSize))
		return;
	const float2 uv = FrameBuffer::GetDynamicResolutionUnadjustedScreenPosition((float2(pixel) + 0.5) / float2(size));
	const float depth = TexMediumDepth[pixel];
	const bool fullCloudRay = depth >= 1.0 - 1e-6;
	float4 position = mul(FrameBuffer::CameraViewProjInverse, float4(uv * float2(2, -2) + float2(-1, 1), depth, 1));
	position.xyz /= position.w;
	float4 color = MainRW[pixel];
	float3 composed = ViewMedium::CompositeViewMedium(PreExposure::Decode(color.rgb), position.xyz, uv, SampColorSampler, fullCloudRay);
#if defined(ATMOSPHERIC_OPTICS) && defined(PHYSICAL_SKY)
	// Halos go on the finished sky and fade out behind thick cloud
	[branch] if (fullCloudRay && SharedData::physSkyData.enabled && AtmosphericOptics::Enabled())
	{
		const float cloudT = SharedData::physSkyData.enableVolumetricClouds ? PhysSky::TexVolTr.SampleLevel(SampColorSampler, FrameBuffer::GetDynamicResolutionAdjustedScreenPosition(uv), 0) : 1.0;
		composed = AtmosphericOptics::ApplyPhysicalSky(composed, normalize(position.xyz), cloudT);
	}
#endif
	color.rgb = PreExposure::Encode(composed);
	MainRW[pixel] = color;
}
