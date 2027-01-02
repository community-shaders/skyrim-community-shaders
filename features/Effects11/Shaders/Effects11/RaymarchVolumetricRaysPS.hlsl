// The UNREAD entries are ShadowSampling.hlsli's other resources, which nothing here reads.
#define ORG_SHARED_CONSTANTS
#define ORG_HEADER_RESOURCES
#include "Common/OrgResources.hlsli"

#define RAYMARCH_VOLUMETRIC_RAYS_RESOURCES(X)                               \
	X(SHARED, ConstantBuffer, Shared, 0)                                    \
	X(SAMPLER, SamplerState, defaultSampler, 0)                             \
	X(EXTERN, Texture2D<float4>, DepthTexture, 17)                          \
	X(EXTERN, Texture2D<float2>, ShadowHeightTexture, 60)                   \
	X(EXTERN, TextureCube<float>, CloudShadowsTexture, 25)                  \
	X(UNREAD_LATCH, DirectionalShadowLightData, DirectionalShadowLight, 98) \
	X(UNREAD, Texture2D<float2>, SharedShadowMap, 18)                       \
	X(UNREAD, Texture2D<sh2>, EnvIBLTexture, 76)                            \
	X(UNREAD, Texture2D<sh2>, SkyIBLTexture, 77)
ORG_PUSH_BLOCK(RAYMARCH_VOLUMETRIC_RAYS_RESOURCES(ORG_HANDLE))

#include "Common/FrameBuffer.hlsli"
#include "Common/Random.hlsli"
#include "Common/SharedData.hlsli"

#define LinearSampler defaultSampler
RAYMARCH_VOLUMETRIC_RAYS_RESOURCES(ORG_RESOURCE)

#include "Common/ShadowSampling.hlsli"

struct VS_OUTPUT_POST
{
	float4 pos: SV_POSITION;
	float2 txcoord0: TEXCOORD0;
};

struct PS_OUTPUT
{
	float Scattering: SV_Target0;
	// Linear depth this texel raymarched with; the bilateral blur + upsample weight against it.
	float Depth: SV_Target1;
};

// Rays march no further than this (game units); a full-length ray reaches a visibility of 1
static const float MaxRayLength = 154117.64;
// Samples fade out with distance from the sun axis through the camera, reaching 0 at this radius
static const float RcpShadowCoverageRadiusSq = 1.0 / (262000.0 * 262000.0);

/** @brief Lit fraction of the view ray up to the pixel, scaled by how much of MaxRayLength it covers. */
float GetVolumetricRaysScattering(float3 positionMS, float noise, float3 cameraOffset)
{
	float pixelDistance = length(positionMS);
	float3 rayDirection = positionMS / max(pixelDistance, 1e-4);
	float rayLength = min(pixelDistance, MaxRayLength);
	float3 sunDirection = SharedData::SunDirection.xyz;

	const uint sampleCount = SharedData::enbSettings.VolumetricRaysSampleCount;
	const float rcpSampleCount = 1.0 / float(sampleCount);

	float visibility = 0.0;

	[loop] for (uint i = 0; i < sampleCount; i++)
	{
		float3 samplePos = rayDirection * ((float(i) + noise) * rcpSampleCount * rayLength);

		float shadow = 1.0;

#if defined(TERRAIN_SHADOWS)
		shadow = TerrainShadows::GetTerrainShadow(samplePos + cameraOffset, LinearSampler);
#endif

#if defined(CLOUD_SHADOWS)
		shadow *= CloudShadows::GetOcclusionShadowMult(samplePos, LinearSampler);
#endif

		float alongSun = dot(samplePos, sunDirection);
		float offsetSq = max(dot(samplePos, samplePos) - alongSun * alongSun, 0.0);
		visibility += shadow * saturate(1.0 - offsetSq * RcpShadowCoverageRadiusSq);
	}

	return saturate(visibility * rcpSampleCount * rayLength / MaxRayLength);
}

PS_OUTPUT main(VS_OUTPUT_POST input)
{
	float2 uv = input.txcoord0;

	float depth = SharedData::GetDepth(uv);
	float4 positionCS = float4(2 * float2(uv.x, -uv.y + 1) - 1, depth, 1);
	float4 positionMS = mul(FrameBuffer::CameraViewProjInverse, positionCS);
	positionMS.xyz /= positionMS.w;

	float noise = Random::InterleavedGradientNoise(input.pos.xy, SharedData::FrameCount);
	float3 cameraOffset = FrameBuffer::CameraPosAdjust.xyz;

	PS_OUTPUT output;
	output.Scattering = GetVolumetricRaysScattering(positionMS.xyz, noise, cameraOffset);
	output.Depth = SharedData::GetScreenDepth(depth);
	return output;
}
