#ifndef __VOLUMETRIC_LIGHTING_REPARTITION_DEPENDENCY_HLSL__
#define __VOLUMETRIC_LIGHTING_REPARTITION_DEPENDENCY_HLSL__

// The volumetric lighting's depth repartition, computed from its exponent. The engine keeps it in two 1D textures of 4096 texels (AE 107035):
// texel i holds pow(i / 4096, k), and pow(i / 4096, 1 / k) in the inverse.

namespace VolumetricLightingRepartition
{
	static const float TexelCount = 4096.0;

	float Texel(float a_index, float a_exponent)
	{
		return pow(clamp(a_index, 0.0, TexelCount - 1.0) / TexelCount, a_exponent);
	}

	/** The texture's linear, clamped sample at a_u, with texels pow(i / 4096, a_exponent). */
	float Sample(float a_u, float a_exponent)
	{
		const float t = a_u * TexelCount - 0.5;
		const float first = floor(t);
		return lerp(Texel(first, a_exponent), Texel(first + 1.0, a_exponent), t - first);
	}
}

#endif  // __VOLUMETRIC_LIGHTING_REPARTITION_DEPENDENCY_HLSL__
