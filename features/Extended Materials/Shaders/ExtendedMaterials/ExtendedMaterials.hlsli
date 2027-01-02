// https://github.com/tgjones/slimshader-cpp/blob/master/src/Shaders/Sdk/Direct3D11/DetailTessellation11/POM.hlsl
// https://github.com/alandtse/SSEShaderTools/blob/main/shaders_vr/ParallaxEffect.h

// https://github.com/marselas/Zombie-Direct3D-Samples/blob/5f53dc2d6f7deb32eb2e5e438d6b6644430fe9ee/Direct3D/ParallaxOcclusionMapping/ParallaxOcclusionMapping.fx
// http://www.diva-portal.org/smash/get/diva2:831762/FULLTEXT01.pdf
// https://bartwronski.files.wordpress.com/2014/03/ac4_gdc.pdf

#ifndef EXTENDED_MATERIALS_HLSLI
#define EXTENDED_MATERIALS_HLSLI

#if defined(TERRAIN_VARIATION)
#	include "TerrainVariation/TerrainVariation.hlsli"
#else
struct StochasticOffsets
{
	float2 offset1;
	float2 offset2;
	float tap1Weight;
};
#endif

struct DisplacementParams
{
	float DisplacementScale;
	float DisplacementOffset;
	float HeightScale;
	float FlattenAmount;
};

#include "ExtendedMaterials/ExtendedMaterialsHeightPyramid.hlsli"
#if defined(EM_TERRAIN_VT_LAND)
#	include "ExtendedMaterials/ExtendedMaterialsTerrainVT.hlsli"
#endif

namespace ExtendedMaterials
{
	static const float ParallaxCheapDistance = 1024.0;
	static const float ParallaxNearShadowQuality = 1.0;
	static const float ParallaxFarShadowQuality = 0.5;
	// Point lights run the shadow trace once per light, so they get a smaller cell budget.
	static const float ParallaxPointShadowQualityScale = 0.25;

	// Cells the view-ray trace may visit; a typical ray needs well under half.
	static const uint ParallaxTraceMaxIterations = 48;
	// Bisection steps on a bracketed crossing before the final secant step.
	static const uint ParallaxTraceBisections = 3;
	// Steps of a view ray over a relief of many texels, for a mesh without height bounds. A ray that crosses more cells takes one step per cell.
	static const float ParallaxMeshSteps = 6.0;

	/// Cells the shadow trace may visit at a quality in (0, 1].
	inline uint ParallaxShadowIterations(float quality)
	{
		return (uint)lerp(4.0, 12.0, saturate(quality));
	}

	float ScaleDisplacement(float displacement, DisplacementParams params)
	{
		return (displacement - 0.5) * params.HeightScale;
	}

	float AdjustDisplacementNormalized(float displacement, DisplacementParams params)
	{
		return (displacement - 0.5) * params.DisplacementScale + 0.5 + params.DisplacementOffset;
	}

	float4 AdjustDisplacementNormalized(float4 displacement, DisplacementParams params)
	{
		return float4(AdjustDisplacementNormalized(displacement.x, params), AdjustDisplacementNormalized(displacement.y, params), AdjustDisplacementNormalized(displacement.z, params), AdjustDisplacementNormalized(displacement.w, params));
	}

	/// Parallax mip of a texture whose texel coordinates change by dxSize and dySize per pixel.
	float GetMipLevelFromTexelGradients(float2 dxSize, float2 dySize)
	{
		// Standard mipmapping uses max here
		float minTexCoordDelta = min(dot(dxSize, dxSize), dot(dySize, dySize));

		// Compute the current mip level  (* 0.5 is effectively computing a square root before )
		float mipLevel = max(0.5 * log2(minTexCoordDelta), 0);

#if !defined(PARALLAX) && !defined(TRUE_PBR)
		mipLevel++;
#endif

#if !defined(EM_VT_BAKE)  // terrain pages do not depend on the upscaler (TerrainVT::BakeMipBias)
		mipLevel += SharedData::MipBias;
#endif

		return floor(max(mipLevel, 0));
	}

	float GetMipLevelFromDims(float2 coords, float2 textureDims)
	{
#if !defined(PARALLAX) && !defined(TRUE_PBR)
		textureDims /= 2.0;
#endif

		float2 texCoordsPerSize = coords * textureDims;
		return GetMipLevelFromTexelGradients(ddx(texCoordsPerSize), ddy(texCoordsPerSize));
	}

	float GetMipLevel(float2 coords, Texture2D<float4> tex)
	{
		float2 textureDims;
		tex.GetDimensions(textureDims.x, textureDims.y);
		return GetMipLevelFromDims(coords, textureDims);
	}

#if defined(LANDSCAPE)
#	include "ExtendedMaterials/ExtendedMaterialsTerrain.hlsli"
#endif
#include "ExtendedMaterials/ExtendedMaterialsParallaxCore.hlsli"
}

#endif  // EXTENDED_MATERIALS_HLSLI
