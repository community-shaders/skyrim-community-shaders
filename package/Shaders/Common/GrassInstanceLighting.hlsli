#ifndef __GRASS_INSTANCE_LIGHTING_DEPENDENCY_HLSL__
#define __GRASS_INSTANCE_LIGHTING_DEPENDENCY_HLSL__

// The includer brings Skylighting, Exponential Height Fog, Physical Sky and Common/ShadowSampling.hlsli with the samplers its stage has.
namespace GrassInstance
{
	/** @param sizeVariance What the instance's scale adds to 1. */
	float3 GetCanopyMiddle(float3 base, float3 up, float canopyHeight, float sizeVariance)
	{
		return base + up * (0.5 * abs(canopyHeight) * (1.0 + sizeVariance));
	}

	/** @param cameraPos Origin of eyeRel, which PerFrame may not match during culling. */
	float3 GetSunAttenuation(float3 eyeRel, float3 cameraPos, SamplerState linearClamp)
	{
		float3 attenuation = 1.0;
#if defined(EXP_HEIGHT_FOG)
		if (SharedData::exponentialHeightFogSettings.enabled)
			attenuation *= ExponentialHeightFog::GetSunlightFogAttenuation(eyeRel, cameraPos);
#endif
#if defined(PHYSICAL_SKY)
		if (SharedData::physSkyData.enabled)
			attenuation *= PhysSky::SampleDirLightTr(linearClamp) * PhysSky::GetDirlightTransmittance(eyeRel + cameraPos, linearClamp, true);
#endif
		if (!SharedData::InInterior)
			attenuation *= ShadowSampling::GetWorldShadow(eyeRel, cameraPos);

		return attenuation;
	}

#if defined(SKYLIGHTING)
	/** @brief Skylighting SH and sun visibility. Vanilla grass biases upward and ignores the visibility. */
	sh2 SampleSkylighting(float3 eyeRel, float3 probeNormal, out float shadowVisibility, bool simpleShading = false)
	{
		shadowVisibility = 1.0;
#	if defined(GRASS_LIGHTING)
		const bool sampleShadow = true;
#	else
		const bool sampleShadow = false;
		probeNormal.z = abs(probeNormal.z);
#	endif

		sh2 result;
		[branch] if (simpleShading)
			result = Skylighting::SampleFast(eyeRel, shadowVisibility, sampleShadow);
		else result = Skylighting::Sample(eyeRel, probeNormal, shadowVisibility, sampleShadow);

		return result;
	}
#endif
}

#endif  // __GRASS_INSTANCE_LIGHTING_DEPENDENCY_HLSL__
