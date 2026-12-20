#include "Common/Color.hlsli"
#include "Common/DummyVSTexCoord.hlsl"
#include "Common/FrameBuffer.hlsli"
#include "Common/PreExposure.hlsli"
#include "Common/SharedData.hlsli"

#if defined(PSHADER) && defined(VOLUMETRIC_LIGHTING) && defined(PHYSICAL_SKY)
#	include "PhysicalSky/Common.hlsli"
#endif

typedef VS_OUTPUT PS_INPUT;

struct PS_OUTPUT
{
	float3 Color: SV_Target0;
};

#if defined(PSHADER)
SamplerState VLSourceSampler : register(s0);
SamplerState LFSourceSampler : register(s1);

Texture2D<float4> VLSourceTex : register(t0);
Texture2D<float4> LFSourceTex : register(t1);

cbuffer PerGeometry : register(b2)
{
	float4 VolumetricLightingColor : packoffset(c0);
};

PS_OUTPUT main(PS_INPUT input)
{
	PS_OUTPUT psout;

	float3 color = 0.0.xxx;

#	if defined(VOLUMETRIC_LIGHTING)
	float2 screenPosition = FrameBuffer::GetDynamicResolutionAdjustedScreenPosition(input.TexCoord);
	float volumetricLightingPower = VLSourceTex.Sample(VLSourceSampler, screenPosition).x;
	float3 volumetricLightingColor = VolumetricLightingColor.xyz;
#		if defined(EFFECTS11)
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
#		endif
#		if defined(PHYSICAL_SKY)
	if (SharedData::physSkyData.enabled)
		volumetricLightingColor *= PhysSky::SampleDirLightTr(VLSourceSampler);
#		endif
	color += volumetricLightingColor * volumetricLightingPower;
#	endif

#	if defined(LENS_FLARE)
	float3 lensFlareColor = LFSourceTex.Sample(LFSourceSampler, input.TexCoord).xyz;
#		if defined(ENABLE_LL)
	color += TransferFunctions::GameGammaToLinear(lensFlareColor);
#		else
	color += lensFlareColor;
#		endif
#	endif

	psout.Color = PreExposure::Encode(color);

	return psout;
}
#endif
