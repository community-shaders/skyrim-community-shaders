#ifndef REAL_RAIN_ORG_HLSLI
#define REAL_RAIN_ORG_HLSLI

// What the sky table, the shells and the curtains (DropSkyLight.hlsl, Layers.hlsl, Curtains.hlsl) share on the render graph
// (src/Features/RealRain/ORGRealRain.cpp). D3D11 binds registers and needs none of it. The Physical Sky, fog and medium
// resources their headers read are too many for the push block, so one handle table holds them. Include before every other
// header, then declare the push block, then expand RAIN_ORG_HEADER_RESOURCES.

#if defined(CS_ORG_BINDLESS)
#	define RAIN_ORG
#	define ORG_SHARED_CONSTANTS
#	define ORG_HEADER_RESOURCES
#	define VIEW_ATMOSPHERE_ORG_HANDLES
#endif
#include "Common/OrgResources.hlsli"

#if defined(RAIN_ORG)
// Mirrors SkyTable() in ORGRealRain.cpp
#	define RAIN_SKY_TABLE(X)                            \
		X(TexTrLut)                                      \
		X(TexSvLut)                                      \
		X(TexSkyTail)                                    \
		X(TexVolTr)                                      \
		X(TexVolLum)                                     \
		X(TexMediumCloudDepth)                           \
		X(TexVolCubeTr)                                  \
		X(TexVolCubeLum)                                 \
		X(TexVolCubeDepth)                               \
		X(ViewAtmosphereLuminance)                       \
		X(ViewAtmosphereTransmittance)                   \
		X(ViewAtmosphereData)                            \
		X(ExponentialHeightFogIntegratedLightScattering) \
		X(ExponentialHeightFogIntegratedLightScatteringFar)

#	define RAIN_SKY_TABLE_FIELD(N) uint OrgHandle_##N;
struct RainSkyTable
{
	RAIN_SKY_TABLE(RAIN_SKY_TABLE_FIELD)
};
#	undef RAIN_SKY_TABLE_FIELD

// Mirrors ORGRealRain.cpp's PassValues, written for each run
struct RainPassValues
{
	float4 Occlusion[4];  // Camera-relative world to the precipitation occlusion map; rows
	float CubeSize;       // Rain volume size, game units
	float OcclusionSize;  // The precipitation occlusion map's size, texels
	float HistoryWeight;  // Share of last frame's curtains in this frame's; 0 without a trace of the last drawn frame
	float Padding;
};
#	define RAIN_DRIFT_TABLE_OFFSET 80u  // Where the shells' drift table starts: right after the pass values

#	define RAIN_SKY_TABLE_STATIC(N) static uint OrgHandle_##N = RainSky.OrgHandle_##N;
// The table's and the pass values' declarations, and the header resources these shaders never read
#	define RAIN_ORG_HEADER_RESOURCES                                          \
		ORG_RESOURCE(LATCH, RainSkyTable, RainSky, 0)                          \
		ORG_RESOURCE(LATCH, RainPassValues, RainPass, 1)                       \
		RAIN_SKY_TABLE(RAIN_SKY_TABLE_STATIC)                                  \
		ORG_RESOURCE(UNREAD, Texture2D<float4>, DepthTexture, 17)              \
		ORG_RESOURCE(UNREAD, Texture3D<float4>, TexApLut, 63)                  \
		ORG_RESOURCE(UNREAD, Texture2D<unorm float>, TexApShadow, 64)          \
		ORG_RESOURCE(UNREAD, Texture2D<float4>, MeanProfile, 69)               \
		ORG_RESOURCE(UNREAD, Texture2D<float4>, TexDiskPhaseLut, 106)          \
		ORG_RESOURCE(UNREAD, TextureCube<float4>, TexLightningReflection, 109) \
		ORG_RESOURCE(UNREAD, Texture3D<float>, TexShadowVolume, 112)           \
		ORG_RESOURCE(UNREAD, Texture2D<float4>, TexLightningChannels, 113)

// A shader's own resources from its list: what RAIN_ORG_HEADER_RESOURCES and SharedData.hlsli declare is left out
#	define RAIN_OWN_SHARED(T, N, R)
#	define RAIN_OWN_LATCH(T, N, R)
#	define RAIN_OWN_SAMPLER(T, N, R) ORG_RESOURCE(SAMPLER, T, N, R)
#	define RAIN_OWN_SRV(T, N, R) ORG_RESOURCE(SRV, T, N, R)
#	define RAIN_OWN_UAV(T, N, R) ORG_RESOURCE(UAV, T, N, R)
#	define ORG_RAIN_RESOURCE(K, T, N, R) RAIN_OWN_##K(T, N, R)
#endif

#endif
