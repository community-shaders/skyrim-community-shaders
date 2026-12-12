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

namespace ExtendedMaterials
{
	static const float ParallaxCheapDistance = 1024.0;
	static const float ParallaxNearShadowQuality = 1.0;
	static const float ParallaxFarShadowQuality = 0.5;
	static const float TerrainParallaxShadowMaxMipLevel = 2.0;

	// Coarse height-map mip for POM march. Distance bias is applied and floored.
	// Grazing bias is omitted — it creates discontinuous hits.
	inline float ComputeParallaxMarchMip(float baseMip, float viewDist)
	{
		float m = baseMip + 1.0;
		m += min(2.0, baseMip * 0.5);
		float farFloor = viewDist > 0.0 ? lerp(0.0, 3.0, saturate((viewDist - 512.0) * rcp(1536.0))) : saturate(baseMip - 1.0);
		m = max(m, farFloor);
		return floor(m);
	}

	inline uint ParallaxShadowTapCount(float quality)
	{
		uint taps = 1;
		if (quality > 0.25)
			taps++;
		if (quality > 0.5)
			taps++;
		if (quality > 0.75)
			taps++;
		return taps;
	}

	// Parallax soft shadow: a ray traced from the shaded height toward the light through the
	// height field, after Tatarchuk 2006 (horizon test) with a cone-traced penumbra (cf. Quilez's
	// SDF soft shadows). Heights and the ray are in the caller's height units; the ray rises one
	// unit per unit of `t`. A tap occludes only where the height field is above the ray, so a
	// cavity is shadowed on the side away from the light rather than darkened wherever its rim
	// is higher than its floor.

	// Penumbra cone: half-shadow width per unit of ray rise. Shadows stay sharp at contact and
	// soften with distance from the occluder.
	static const float ParallaxShadowPenumbra = 0.35;
	// Cap on the footprint widening, as a fraction of the height range.
	static const float ParallaxShadowMaxFootprint = 0.25;

	struct ParallaxShadowRay
	{
		float2 uvPerRise;  // UV offset per unit of ray rise
		float riseMax;     // rise from the origin to the top of the height range
		float footprint;   // ray rise across one height-map texel at the sampled mip
	};

	/// Builds the shadow ray for light L (tangent space) from height h0.
	/// uvPerHeight: UV parallax offset per height unit (the POM march's maxHeight / height range).
	/// hTop, hRange: top and extent of the height range. texelUV: one texel of the sampled mip, in UV.
	inline ParallaxShadowRay MakeParallaxShadowRay(float3 L, float uvPerHeight, float h0, float hTop, float hRange, float texelUV)
	{
		ParallaxShadowRay ray;
		// Same slope compression as the POM view ray (GetParallaxCoords), so the shadowed
		// height field is the one the displacement shows, and grazing light stays bounded.
		ray.uvPerRise = L.xy * rcp(saturate(L.z) * 0.7 + 0.3) * uvPerHeight;
		ray.riseMax = max(hTop - h0, 0.0);
		// A coarse mip averages each texel, so an occluder edge is only known to within one
		// texel. Mapped to ray rise, that uncertainty widens the penumbra: distant surfaces get
		// soft, stable shadows instead of hard-edged blobs of averaged height.
		ray.footprint = min(texelUV * rcp(max(length(ray.uvPerRise), 1e-6)), ParallaxShadowMaxFootprint * hRange);
		return ray;
	}

	/// False when the ray cannot find an occluder: the origin is at the top of the height
	/// range, or the whole ray stays inside the origin texel (light near the normal).
	inline bool ParallaxShadowRayIsUseful(ParallaxShadowRay ray)
	{
		return ray.riseMax > 1e-4 && ray.riseMax > 0.5 * ray.footprint;
	}

	/// Rise of tap i of tapCount. Taps are stratified with per-pixel jitter (resolved by TAA)
	/// and spaced quadratically, so near-contact detail gets the densest sampling.
	inline float ParallaxShadowTapRise(ParallaxShadowRay ray, uint i, uint tapCount, float noise)
	{
		float u = (i + 0.25 + 0.5 * noise) * rcp((float)tapCount);
		return ray.riseMax * u * u;
	}

	/// Fraction of the light cone that clears the height h sampled at rise t above h0.
	inline float ParallaxShadowTapVisibility(ParallaxShadowRay ray, float h0, float t, float h)
	{
		float clearance = h0 + t - h;
		return saturate((clearance + ray.footprint) * rcp(t * ParallaxShadowPenumbra + ray.footprint + 1e-5));
	}

	inline float ParallaxShadowFinish(float visibility)
	{
		return visibility * visibility * (3.0 - 2.0 * visibility);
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

	float GetMipLevelFromDims(float2 coords, float2 textureDims)
	{
#if !defined(PARALLAX) && !defined(TRUE_PBR)
		textureDims /= 2.0;
#endif

		float2 texCoordsPerSize = coords * textureDims;

		// Compute the current gradients:
		float2 dxSize = ddx(texCoordsPerSize);
		float2 dySize = ddy(texCoordsPerSize);

		// Standard mipmapping uses max here
		float minTexCoordDelta = min(dot(dxSize, dxSize), dot(dySize, dySize));

		// Compute the current mip level  (* 0.5 is effectively computing a square root before )
		float mipLevel = max(0.5 * log2(minTexCoordDelta), 0);

#if !defined(PARALLAX) && !defined(TRUE_PBR)
		mipLevel++;
#endif

		return floor(max(mipLevel + SharedData::MipBias, 0));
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
