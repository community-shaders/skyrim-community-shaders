// Drawn by EnginePorts/ImageSpace, with the FrameBuffer the engine's draw had bound.
#define ORG_SHARED_CONSTANTS
// Physical Sky's header reads its transmittance LUT here. Every form lists it, so the push block is the same without PHYSICAL_SKY.
#define ORG_SHARED_FRAMEBUFFER_AT PerGeometryAt
#define ORG_HEADER_RESOURCES
#include "Common/OrgEngineConstants.hlsli"
#include "Common/OrgResources.hlsli"
#define ISCOMPOSITE_ORG_RESOURCES(X)                            \
	X(SHARED, ConstantBuffer, Shared, 0)                        \
	X(SRV, Texture2D<float4>, VLSourceTex, 0)                   \
	X(SAMPLER, SamplerState, VLSourceSampler, 0)                \
	X(EXTERN, Texture2D<float4>, TexTrLut, 61)                  \
	X(LATCH, OrgEngineConstantsAt, PerGeometryAt, 2)            \
	X(UNREAD, Texture2D<float4>, DepthTexture, 17)              \
	X(UNREAD, Texture2D<float4>, TexSvLut, 62)                  \
	X(UNREAD, Texture3D<float4>, TexApLut, 63)                  \
	X(UNREAD, Texture2D<unorm float>, TexApShadow, 64)          \
	X(UNREAD, Texture2D<float4>, TexSkyTail, 66)                \
	X(UNREAD, Texture2D<float4>, TexDiskPhaseLut, 106)          \
	X(UNREAD, Texture2D<float4>, TexLightningChannels, 113)     \
	X(UNREAD, TextureCube<float4>, TexLightningReflection, 109) \
	X(UNREAD, Texture2D<float>, TexVolTr, 110)                  \
	X(UNREAD, Texture2D<float4>, TexVolLum, 111)                \
	X(UNREAD, Texture3D<float>, TexShadowVolume, 112)           \
	X(UNREAD, TextureCube<float>, TexVolCubeTr, 114)            \
	X(UNREAD, TextureCube<float4>, TexVolCubeLum, 115)          \
	X(UNREAD, TextureCube<float4>, TexVolCubeDepth, 67)         \
	X(UNREAD, Texture2D<float4>, MeanProfile, 69)               \
	X(UNREAD, TextureCube<float>, CloudShadowsTexture, 25)      \
	X(UNREAD, Texture2D<float4>, EnvIBLTexture, 76)             \
	X(UNREAD, Texture2D<float4>, SkyIBLTexture, 77)
ORG_PUSH_BLOCK(ISCOMPOSITE_ORG_RESOURCES(ORG_HANDLE))
ISCOMPOSITE_ORG_RESOURCES(ORG_RESOURCE)

#include "Common/Color.hlsli"
#include "Common/DummyVSTexCoord.hlsl"
#include "Common/FrameBuffer.hlsli"
#include "Common/PreExposure.hlsli"
#include "Common/SharedData.hlsli"

#if defined(PSHADER) && defined(PHYSICAL_SKY)
#	include "Common/PhysicalSky/Common.hlsli"
#endif

typedef VS_OUTPUT PS_INPUT;

struct PS_OUTPUT
{
	float3 Color: SV_Target0;
};

#if defined(PSHADER)
static float4 VolumetricLightingColor = OrgEngineRow(PerGeometryAt, 0);

PS_OUTPUT main(PS_INPUT input)
{
	PS_OUTPUT psout;

	float2 screenPosition = FrameBuffer::GetDynamicResolutionAdjustedScreenPosition(input.TexCoord);
	float volumetricLightingPower = VLSourceTex.Sample(VLSourceSampler, screenPosition).x;
	float3 volumetricLightingColor = VolumetricLightingColor.xyz;
#	if defined(EFFECTS11)
	// Interior Sun cells (interior with directional shadows) keep the game's rays, so no preset cap or grade there
	if (SharedData::enbSettings.Enable && !(SharedData::InInterior && SharedData::HasDirectionalShadows)) {
		// Preset intensities are far above vanilla, so the accumulated power must be capped or the rays become a flat veil
		volumetricLightingPower = saturate(volumetricLightingPower);
		// The game blends the custom colour with the sunlight, which Effects 11 has graded as direct lighting; undo that grade on the sunlight share
		float3 customColorShare = SharedData::enbSettings.GameVolumetricRaysCustomColor * SharedData::enbSettings.GameVolumetricRaysCustomContribution;
		volumetricLightingColor = (volumetricLightingColor - customColorShare) * SharedData::enbSettings.GameVolumetricRaysLightScale + customColorShare;
		volumetricLightingColor = lerp(volumetricLightingColor, dot(volumetricLightingColor, 1.0 / 3.0), SharedData::enbSettings.VolumetricRaysDesaturation);
		volumetricLightingColor *= SharedData::enbSettings.VolumetricRaysColorFilter;
	}
#	endif
#	if defined(PHYSICAL_SKY)
	if (SharedData::physSkyData.enabled)
		volumetricLightingColor *= PhysSky::SampleDirLightTr(VLSourceSampler);
#	endif

	psout.Color = PreExposure::Encode(volumetricLightingColor * volumetricLightingPower);

	return psout;
}
#endif
