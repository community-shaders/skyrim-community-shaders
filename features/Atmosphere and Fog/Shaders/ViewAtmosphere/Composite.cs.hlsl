// Dual-target (Common/OrgResources.hlsli). D3D11 binds the registers below. The ORG pass
// (src/Features/ViewAtmosphere/ORGViewAtmosphere.cpp) passes heap handles in the push block, with the
// shared constants and the included feature headers' resources. The list is the same in every permutation.
// With PHYSICAL_SKY the shader reads Physical Sky's transmittance LUT (the fog's sun light), the clouds' filtered targets
// and their depth (Common/ViewMedium.hlsli) and the lightning channels. It reads nothing else of Physical Sky's header.
#define COMPUTESHADER
#define PS_SKY_SAMPLERS
#define MEDIUM_COMPOSITE
#if defined(CS_ORG_BINDLESS)
#	define ORG_SHARED_CONSTANTS
#	define ORG_HEADER_RESOURCES
#	define VIEW_ATMOSPHERE_ORG_HANDLES
#endif
#include "Common/OrgResources.hlsli"

#define VIEW_ATMOSPHERE_COMPOSITE_RESOURCES(X)                                         \
	X(SHARED, ConstantBuffer, Shared, 0)                                               \
	X(SAMPLER, SamplerState, SampColorSampler, 0)                                      \
	X(SRV, Texture2D<float>, TexMediumDepth, 40)                                       \
	X(UAV, RWTexture2D<float4>, MainRW, 0)                                             \
	X(EXTERN, Texture3D<float4>, ViewAtmosphereLuminance, 125)                         \
	X(EXTERN, Texture3D<float4>, ViewAtmosphereTransmittance, 126)                     \
	X(EXTERN, StructuredBuffer<uint>, ViewAtmosphereData, 127)                         \
	X(EXTERN, Texture3D<float4>, ExponentialHeightFogIntegratedLightScattering, 19)    \
	X(EXTERN, Texture3D<float4>, ExponentialHeightFogIntegratedLightScatteringFar, 22) \
	X(EXTERN, Texture2D<sh2>, EnvIBLTexture, 76)                                       \
	X(EXTERN, Texture2D<sh2>, SkyIBLTexture, 77)                                       \
	X(EXTERN, TextureCube<float3>, EnvTexture, 31)                                     \
	X(EXTERN, Texture2D<float4>, TexMediumCloudDepth, 41)                              \
	X(EXTERN, Texture2D<float4>, TexTrLut, 61)                                         \
	X(EXTERN, Texture2D<float>, TexVolTr, 110)                                         \
	X(EXTERN, Texture2D<float4>, TexVolLum, 111)                                       \
	X(EXTERN, Texture2D<float4>, TexLightningChannels, 113)                            \
	X(UNREAD, TextureCube<float3>, EnvReflectionsTexture, 30)                          \
	X(UNREAD, Texture2D<float4>, DepthTexture, 17)                                     \
	X(UNREAD, SamplerState, SampTr, 3)                                                 \
	X(UNREAD, SamplerState, SampSv, 4)                                                 \
	X(UNREAD, Texture2D<float4>, TexSvLut, 62)                                         \
	X(UNREAD, Texture3D<float4>, TexApLut, 63)                                         \
	X(UNREAD, Texture2D<unorm float>, TexApShadow, 64)                                 \
	X(UNREAD, Texture2D<float4>, TexSkyTail, 66)                                       \
	X(UNREAD, TextureCube<float4>, TexVolCubeDepth, 67)                                \
	X(UNREAD, Texture2D<float4>, MeanProfile, 69)                                      \
	X(UNREAD, Texture2D<float4>, TexDiskPhaseLut, 106)                                 \
	X(UNREAD, TextureCube<float4>, TexLightningReflection, 109)                        \
	X(UNREAD, Texture3D<float>, TexShadowVolume, 112)                                  \
	X(UNREAD, TextureCube<float>, TexVolCubeTr, 114)                                   \
	X(UNREAD, TextureCube<float4>, TexVolCubeLum, 115)
ORG_PUSH_BLOCK(VIEW_ATMOSPHERE_COMPOSITE_RESOURCES(ORG_HANDLE))
VIEW_ATMOSPHERE_COMPOSITE_RESOURCES(ORG_RESOURCE)

#include "Common/SharedData.hlsli"
#ifdef PHYSICAL_SKY
#	include "PhysicalSky/Common.hlsli"
#endif
#ifdef EXP_HEIGHT_FOG
#	include "ExponentialHeightFog/ExponentialHeightFog.hlsli"
#endif
#ifdef EXTENDED_HORIZON
#	include "Common/ExtendedHorizon.hlsli"
#endif
#include "Common/ViewMedium.hlsli"

[numthreads(8, 8, 1)] void main(uint2 pixel : SV_DispatchThreadID) {
	uint2 size;
	MainRW.GetDimensions(size.x, size.y);
	const uint2 activeSize = uint2(clamp(float2(size) * FrameBuffer::DynamicResolutionParams1.xy, 1.0, float2(size)));
	if (any(pixel >= activeSize))
		return;
	const float2 uv = FrameBuffer::GetDynamicResolutionUnadjustedScreenPosition((float2(pixel) + 0.5) / float2(size));
	const float depth = TexMediumDepth[pixel];
#ifdef EXTENDED_HORIZON
	const bool fullCloudRay = ExtendedHorizon::Enabled() ? depth > ExtendedHorizon::SkyDepthThreshold : depth >= 1.0 - 1e-6;
#else
	const bool fullCloudRay = depth >= 1.0 - 1e-6;
#endif
	float4 position = mul(FrameBuffer::CameraViewProjInverse, float4(uv * float2(2, -2) + float2(-1, 1), depth, 1));
	position.xyz /= position.w;
#ifdef EXTENDED_HORIZON
	if (ExtendedHorizon::Enabled() && fullCloudRay && !ViewAtmosphere::Enabled()) {
		const float skyRayLength = length(position.xyz);
		position.xyz *= max(skyRayLength, SharedData::extendedHorizonSettings.farWaterDistance) / max(skyRayLength, 1e-4);
	}
#endif
	float4 color = MainRW[pixel];
	color.rgb = PreExposure::Encode(ViewMedium::CompositeViewMedium(PreExposure::Decode(color.rgb), position.xyz, uv, SampColorSampler, fullCloudRay));
	MainRW[pixel] = color;
}
