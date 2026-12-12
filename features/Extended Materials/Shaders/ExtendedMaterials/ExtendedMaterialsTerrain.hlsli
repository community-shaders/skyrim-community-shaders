// Landscape height sampling and blending (namespace ExtendedMaterials, LANDSCAPE).

#ifndef EXTENDED_MATERIALS_TERRAIN_HLSLI
#define EXTENDED_MATERIALS_TERRAIN_HLSLI

// Shared mip for all six landscape layers from color-map UV derivatives.
// maxTexDim is for POM step sizing (one GetDimensions).
void InitializeTerrainMipLevels(float2 coords, out float mipLevels[6], out float maxTexDim)
{
	float2 textureDims;
	TexColorSampler.GetDimensions(textureDims.x, textureDims.y);
	maxTexDim = max(textureDims.x, textureDims.y);
	float mip = GetMipLevelFromDims(coords, textureDims);
	[unroll] for (uint i = 0; i < 6; i++)
		mipLevels[i] = mip;
}

inline float4 TerrainParallaxTexSample(Texture2D tex, float2 uv, float mipLevel, StochasticOffsets sharedOffset, uint layerIndex)
{
#if defined(TERRAIN_VARIATION)
	return StochasticEffectParallax(tex, SampTerrainParallaxSampler, uv, mipLevel, sharedOffset);
#else
	return tex.SampleLevel(SampTerrainParallaxSampler, uv, mipLevel);
#endif
}

#define HEIGHT_POWER 2
#define HEIGHT_MULT 8

// Skip layers whose weight × HeightScale is below this fraction of the dominant layer.
// Only used for linear height blends; vertex weights fade smoothly before the gate trips.
static const float TERRAIN_LAYER_GATE_EPS = 0.02;

inline float TerrainMaxWeightedHeightScaleW(float4 w1, float2 w2, DisplacementParams params[6])
{
	return max(params[0].HeightScale * w1.x, max(params[1].HeightScale * w1.y, max(params[2].HeightScale * w1.z,
																				   max(params[3].HeightScale * w1.w, max(params[4].HeightScale * w2.x, params[5].HeightScale * w2.y)))));
}

// Gate for march / secant / shadows (heightBlend ≤ 1). Height-sharpened passes keep every
// layer so small weights can still rise.
inline float TerrainLayerGateThreshold(float heightBlend, float4 w1, float2 w2, DisplacementParams params[6])
{
	return heightBlend <= 1.0 ? TERRAIN_LAYER_GATE_EPS * TerrainMaxWeightedHeightScaleW(w1, w2, params) : 0.0;
}

float TerrainWeightedHeightSum(float heights[6], float weights[6])
{
	float totalHeight = 0;
	[unroll] for (int i = 0; i < 6; i++)
	{
		totalHeight += heights[i] * weights[i];
	}
	return totalHeight;
}

// Scales the six layer weights to sum to 1.
void NormalizeTerrainWeights(inout float weights[6])
{
	float wsum = 0;
	[unroll] for (int i = 0; i < 6; i++)
	{
		wsum += weights[i];
	}
	float invwsum = rcp(max(wsum, 1e-6));
	[unroll] for (int j = 0; j < 6; j++)
	{
		weights[j] *= invwsum;
	}
}

// The landscape vertex weights w1.xyzw, w2.xy as six weights summing to 1.
void GetNormalizedTerrainWeights(float4 w1, float2 w2, out float weights[6])
{
	weights[0] = w1.x;
	weights[1] = w1.y;
	weights[2] = w1.z;
	weights[3] = w1.w;
	weights[4] = w2.x;
	weights[5] = w2.y;
	NormalizeTerrainWeights(weights);
}

void CopyTerrainWeights(float src[6], out float dst[6])
{
	[unroll] for (int i = 0; i < 6; i++)
	{
		dst[i] = src[i];
	}
}

// The part of a landscape height blend that depends only on the vertex weights and blend factor.
// The POM march blends four taps per step with the same weights, so this is prepared once per
// pixel (PrepareTerrainHeightBlend) instead of once per step and tap.
struct TerrainHeightBlend
{
	float heightBlend;         // 1 + blendFactor * HEIGHT_POWER; > 1 sharpens by height
	float logHeightBlend;      // log2(heightBlend)
	float layerGateThreshold;  // TerrainLayerGateThreshold of the raw vertex weights
	float baseWeights[6];      // vertex weights normalized to sum to 1
	float logBaseWeights[6];   // log2(abs(baseWeights)), read only when sharpening
};

TerrainHeightBlend PrepareTerrainHeightBlend(float blendFactor, float4 w1, float2 w2, DisplacementParams params[6])
{
	TerrainHeightBlend blend;
	blend.heightBlend = 1 + blendFactor * HEIGHT_POWER;
	blend.logHeightBlend = log2(blend.heightBlend);
	blend.layerGateThreshold = TerrainLayerGateThreshold(blend.heightBlend, w1, w2, params);
	GetNormalizedTerrainWeights(w1, w2, blend.baseWeights);
	[unroll] for (int i = 0; i < 6; i++)
	{
		blend.logBaseWeights[i] = log2(abs(blend.baseWeights[i]));
	}
	return blend;
}

// Height-sharpened weights for one tap, heightBlend > 1:
// pow(w * heightBlend^(HEIGHT_MULT * h), heightBlend), renormalized.
// When all heights are nearly equal the base weights come back unchanged, so pow() is not
// applied to vertex weights alone (which hardens triangle borders).
void SharpenTerrainWeights(TerrainHeightBlend blend, float heights[6], out float weights[6])
{
	float hMin = heights[0];
	float hMax = heights[0];
	[unroll] for (int i = 1; i < 6; i++)
	{
		hMin = min(hMin, heights[i]);
		hMax = max(hMax, heights[i]);
	}

	[branch] if ((hMax - hMin) > 1e-3)
	{
		// pow(w * heightBlend^(HEIGHT_MULT * h), heightBlend)
		// = exp2(heightBlend * (log2(w) + HEIGHT_MULT * h * log2(heightBlend)))
		[unroll] for (int j = 0; j < 6; j++)
		{
			float logWeight = blend.logBaseWeights[j] + (HEIGHT_MULT * heights[j]) * blend.logHeightBlend;
			weights[j] = min(100, exp2(blend.heightBlend * logWeight));
		}
		NormalizeTerrainWeights(weights);
	}
	else
	{
		CopyTerrainWeights(blend.baseWeights, weights);
	}
}

// Normalized landscape weights for one tap, height-sharpened when heightBlend > 1,
// and the height they blend to.
void ProcessTerrainHeightWeights(TerrainHeightBlend blend, float heights[6], out float weights[6], out float totalHeight)
{
	[branch] if (blend.heightBlend > 1.0)
	{
		SharpenTerrainWeights(blend, heights, weights);
	}
	else
	{
		CopyTerrainWeights(blend.baseWeights, weights);
	}

	totalHeight = TerrainWeightedHeightSum(heights, weights);
}

// Per-layer height fetches for the six landscape layers. Texture registers cannot be indexed
// by a loop variable, so EM_TERRAIN_FOREACH_LAYER(M) expands M once per layer with that layer's
// textures and vertex weight. A layer is fetched only when its weight passes the 0.01 floor and
// the layer gate; otherwise its height stays 0.
// TRUE_PBR reads the PBR displacement maps of tiles that have one. The legacy path reads the
// Terrain Helper displacement map when the permutation has it, else the color map's alpha.
#if defined(TRUE_PBR)

// Pass fully scoped PBR::TerrainFlags; FXC does not expand macros inside `::`.
#	define EM_TERRAIN_LAYER_SCALAR(N, TILEFLAG, TEX, WGT)                                                                     \
		[branch] if ((PBRFlags & (TILEFLAG)) != 0 && (WGT) > 0.01 && (WGT) * params[N].HeightScale >= layerGateThreshold)      \
		{                                                                                                                      \
			heights[N] = ScaleDisplacement(TerrainParallaxTexSample(TEX, coords, mipLevels[N], sharedOffset, N).x, params[N]); \
		}

// Bounds counterpart: a layer the blend weighs contributes its pyramid range when it is
// fetched and 0 (the height it then keeps) when it is not.
#	define EM_TERRAIN_LAYER_BOUNDS(N, TILEFLAG, TEX, WGT)                                                                    \
		[branch] if (blend.baseWeights[N] > 0.0)                                                                              \
		{                                                                                                                     \
			float2 r = 0.0;                                                                                                   \
			[branch] if ((PBRFlags & (TILEFLAG)) != 0 && (WGT) > 0.01 && (WGT) * params[N].HeightScale >= layerGateThreshold) \
				r = TerrainLayerPyramidBounds(N, uv, level, params[N], sharedOffset);                                         \
			lo = min(lo, r.x);                                                                                                \
			hi = max(hi, r.y);                                                                                                \
		}

#	define EM_TERRAIN_FOREACH_LAYER(M)                                                      \
		M(0, PBR::TerrainFlags::LandTile0HasDisplacement, TexLandDisplacement0Sampler, w1.x) \
		M(1, PBR::TerrainFlags::LandTile1HasDisplacement, TexLandDisplacement1Sampler, w1.y) \
		M(2, PBR::TerrainFlags::LandTile2HasDisplacement, TexLandDisplacement2Sampler, w1.z) \
		M(3, PBR::TerrainFlags::LandTile3HasDisplacement, TexLandDisplacement3Sampler, w1.w) \
		M(4, PBR::TerrainFlags::LandTile4HasDisplacement, TexLandDisplacement4Sampler, w2.x) \
		M(5, PBR::TerrainFlags::LandTile5HasDisplacement, TexLandDisplacement5Sampler, w2.y)

#else

#	define EM_TERRAIN_LAYER_SCALAR(N, THFLAG, THSAMPLER, COLSAMPLER, WGT)                                                                \
		if ((WGT) > 0.01 && (WGT) * params[N].HeightScale >= layerGateThreshold) {                                                        \
			[branch] if ((Permutation::ExtraFeatureDescriptor & (THFLAG)) != 0)                                                           \
			{                                                                                                                             \
				heights[N] = ScaleDisplacement(TerrainParallaxTexSample(THSAMPLER, coords, mipLevels[N], sharedOffset, N).x, params[N]);  \
			}                                                                                                                             \
			else                                                                                                                          \
			{                                                                                                                             \
				heights[N] = ScaleDisplacement(TerrainParallaxTexSample(COLSAMPLER, coords, mipLevels[N], sharedOffset, N).w, params[N]); \
			}                                                                                                                             \
		}

#	define EM_TERRAIN_LAYER_BOUNDS(N, THFLAG, THSAMPLER, COLSAMPLER, WGT)                    \
		[branch] if (blend.baseWeights[N] > 0.0)                                              \
		{                                                                                     \
			float2 r = 0.0;                                                                   \
			[branch] if ((WGT) > 0.01 && (WGT) * params[N].HeightScale >= layerGateThreshold) \
				r = TerrainLayerPyramidBounds(N, uv, level, params[N], sharedOffset);         \
			lo = min(lo, r.x);                                                                \
			hi = max(hi, r.y);                                                                \
		}

#	define EM_TERRAIN_FOREACH_LAYER(M)                                                                                 \
		M(0, Permutation::ExtraFeatureFlags::THLand0HasDisplacement, TexLandTHDisp0Sampler, TexColorSampler, w1.x)      \
		M(1, Permutation::ExtraFeatureFlags::THLand1HasDisplacement, TexLandTHDisp1Sampler, TexLandColor2Sampler, w1.y) \
		M(2, Permutation::ExtraFeatureFlags::THLand2HasDisplacement, TexLandTHDisp2Sampler, TexLandColor3Sampler, w1.z) \
		M(3, Permutation::ExtraFeatureFlags::THLand3HasDisplacement, TexLandTHDisp3Sampler, TexLandColor4Sampler, w1.w) \
		M(4, Permutation::ExtraFeatureFlags::THLand4HasDisplacement, TexLandTHDisp4Sampler, TexLandColor5Sampler, w2.x) \
		M(5, Permutation::ExtraFeatureFlags::THLand5HasDisplacement, TexLandTHDisp5Sampler, TexLandColor6Sampler, w2.y)

#endif

/// Raw ScaleDisplacement (min, max) of landscape layer `layer` over the level-`level` cell at uv.
float2 TerrainLayerPyramidBounds(uint layer, float2 uv, uint level, DisplacementParams layerParams, StochasticOffsets sharedOffset)
{
	const uint slice = HeightPyramidSlice(layer);
#if defined(TERRAIN_VARIATION)
	const float2 raw = PyramidBoundsStochastic(slice, level, uv, sharedOffset);
#else
	const float2 raw = PyramidBounds(slice, level, uv);
#endif
	const float a = ScaleDisplacement(raw.x, layerParams);
	const float b = ScaleDisplacement(raw.y, layerParams);
	return float2(min(a, b), max(a, b));
}

/// Blended landscape height at coords with a prepared blend (PrepareTerrainHeightBlend of the same w1, w2).
float GetTerrainHeightPrepared(float screenNoise, PS_INPUT input, float2 coords, float mipLevels[6], DisplacementParams params[6], TerrainHeightBlend blend, float4 w1, float2 w2,
	StochasticOffsets sharedOffset,
	out float weights[6])
{
	float layerGateThreshold = blend.layerGateThreshold;
	float heights[6] = { 0, 0, 0, 0, 0, 0 };

	EM_TERRAIN_FOREACH_LAYER(EM_TERRAIN_LAYER_SCALAR)

	float total = 0.0;
	ProcessTerrainHeightWeights(blend, heights, weights, total);
	return total;
}

float GetTerrainHeight(float screenNoise, PS_INPUT input, float2 coords, float mipLevels[6], DisplacementParams params[6], float blendFactor, float4 w1, float2 w2,
	StochasticOffsets sharedOffset,
	out float weights[6])
{
	return GetTerrainHeightPrepared(screenNoise, input, coords, mipLevels, params, PrepareTerrainHeightBlend(blendFactor, w1, w2, params), w1, w2, sharedOffset, weights);
}

/// Raw (min, max) of the blended landscape height over the level-`level` cell at uv. The blend
/// normalizes its weights (ProcessTerrainHeightWeights), so the result is a convex mix of the
/// weighted layers' heights and lies within the union of their ranges, height sharpening included.
float2 TerrainHeightBounds(float2 uv, uint level, DisplacementParams params[6], TerrainHeightBlend blend, float4 w1, float2 w2, StochasticOffsets sharedOffset)
{
	float layerGateThreshold = blend.layerGateThreshold;
	float lo = 1e6;
	float hi = -1e6;

	EM_TERRAIN_FOREACH_LAYER(EM_TERRAIN_LAYER_BOUNDS)

	return lo <= hi ? float2(lo, hi) : 0.0;
}

#undef EM_TERRAIN_LAYER_SCALAR
#undef EM_TERRAIN_LAYER_BOUNDS
#undef EM_TERRAIN_FOREACH_LAYER

/// Finest pyramid level all weighted layers allow at `mip` (the coarsest of their minimums).
uint TerrainPyramidMinLevel(TerrainHeightBlend blend, float mip)
{
	uint level = 0;
	[unroll] for (uint i = 0; i < 6; i++)
	{
		[branch] if (blend.baseWeights[i] > 0.0)
			level = max(level, PyramidMinLevel(HeightPyramidSlice(i), mip));
	}
	return level;
}

/// Height texels per UV at `mip` of the densest weighted layer.
float TerrainPyramidTexelsPerUV(TerrainHeightBlend blend, float mip)
{
	float texels = 1.0;
	[unroll] for (uint i = 0; i < 6; i++)
	{
		[branch] if (blend.baseWeights[i] > 0.0)
			texels = max(texels, PyramidTexelsPerUV(HeightPyramidSlice(i), mip));
	}
	return texels;
}

/// The march's height units: normalized height = raw blended height * heightNorm + 0.5, and
/// maxHeight UV of parallax per normalized unit (0.1 per raw unit on both paths).
struct TerrainHeightUnits
{
	float scale;
	float heightNorm;
	float maxHeight;
};

TerrainHeightUnits GetTerrainHeightUnits(float4 w1, float2 w2, DisplacementParams params[6])
{
	TerrainHeightUnits units;
#if defined(TRUE_PBR)
	units.scale = TerrainMaxWeightedHeightScaleW(w1, w2, params);
	units.heightNorm = rcp(max(units.scale, 1e-4));
#else
	units.scale = 1.0;
	units.heightNorm = 1.0;
#endif
	units.maxHeight = 0.1 * units.scale;
	return units;
}

/// Normalized blended height at uv, for the trace.
float TerrainTraceHeight(float2 uv, PS_INPUT input, float mipLevels[6], DisplacementParams params[6], TerrainHeightBlend blend, float4 w1, float2 w2, StochasticOffsets sharedOffset, float heightNorm, float screenNoise)
{
	float weights[6];
	return GetTerrainHeightPrepared(screenNoise, input, uv, mipLevels, params, blend, w1, w2, sharedOffset, weights) * heightNorm + 0.5;
}

#define EM_TRACE_SUFFIX Terrain
#define EM_TRACE_PARAMS , PS_INPUT input, float mipLevels[6], DisplacementParams params[6], TerrainHeightBlend blend, float4 w1, float2 w2, StochasticOffsets sharedOffset, float heightNorm, float screenNoise
#define EM_TRACE_BOUNDS(UV, LEVEL) (TerrainHeightBounds(UV, LEVEL, params, blend, w1, w2, sharedOffset) * heightNorm + 0.5)
#define EM_TRACE_HEIGHT(UV) TerrainTraceHeight(UV, input, mipLevels, params, blend, w1, w2, sharedOffset, heightNorm, screenNoise)
#include "ExtendedMaterials/ExtendedMaterialsHeightTrace.hlsli"

#if defined(TRUE_PBR)
static const uint TERRAIN_DISPLACEMENT_MASK = (1u << 6u) | (1u << 7u) | (1u << 8u) | (1u << 9u) | (1u << 10u) | (1u << 11u);
#endif

inline bool TerrainHasAnyDisplacement()
{
#if defined(TRUE_PBR)
	return (PBRFlags & TERRAIN_DISPLACEMENT_MASK) != 0;
#else
	return SharedData::extendedMaterialSettings.EnableTerrainParallax ||
	       (Permutation::ExtraFeatureDescriptor & Permutation::ExtraFeatureFlags::THLandHasDisplacement) != 0;
#endif
}

inline float TerrainMaxWeightedHeightScale(PS_INPUT input, DisplacementParams params[6])
{
	return TerrainMaxWeightedHeightScaleW(input.LandBlendWeights1, input.LandBlendWeights2.xy, params);
}

/// Raw blended height at coords that the landscape shadows start from (vertex weights, no height sharpening).
bool ComputeTerrainParallaxShadowBaseHeight(PS_INPUT input, float2 coords, float mipLevels[6], float quality, float noise, DisplacementParams params[6], StochasticOffsets sharedOffset, out float sh0)
{
	sh0 = 0.0;
	if (!TerrainHasAnyDisplacement())
		return false;

	float weights[6] = { 0, 0, 0, 0, 0, 0 };
	sh0 = GetTerrainHeight(noise, input, coords, mipLevels, params, 0.0, input.LandBlendWeights1, input.LandBlendWeights2.xy, sharedOffset, weights);
	return true;
}

/// Landscape parallax soft shadow toward tangent-space light L from raw height sh0, visiting
/// at most `iterations` pyramid cells. Blends like ComputeTerrainParallaxShadowBaseHeight.
float TerrainParallaxSoftShadow(PS_INPUT input, float2 coords, float mipLevels[6], float3 L, float sh0, uint iterations, float noise, DisplacementParams params[6], StochasticOffsets sharedOffset)
{
	const float4 w1 = input.LandBlendWeights1;
	const float2 w2 = input.LandBlendWeights2.xy;
	const TerrainHeightBlend blend = PrepareTerrainHeightBlend(0.0, w1, w2, params);
	const TerrainHeightUnits units = GetTerrainHeightUnits(w1, w2, params);

	const float h0 = sh0 * units.heightNorm + 0.5;
	const float hMax = TerrainHeightBounds(coords, PyramidLevels - 1, params, blend, w1, w2, sharedOffset).y * units.heightNorm + 0.5;
	const ParallaxShadowRay ray = MakeParallaxShadowRay(L, units.maxHeight, h0, hMax, rcp(TerrainPyramidTexelsPerUV(blend, mipLevels[0])));
	[branch] if (ray.riseMax <= 1e-4) return 1.0;

	const float visibility = TraceParallaxShadowTerrain(coords, h0, ray, TerrainPyramidMinLevel(blend, mipLevels[0]), iterations, noise,
		input, mipLevels, params, blend, w1, w2, sharedOffset, units.heightNorm, noise);
	return ParallaxShadowFinish(visibility);
}

/// Point-light landscape shadow: runs once per light, so it gets the point-light cell budget.
float GetParallaxSoftShadowMultiplierTerrain(PS_INPUT input, float2 coords, float mipLevels[6], float3 L, float sh0, float quality, float noise, DisplacementParams params[6], StochasticOffsets sharedOffset)
{
	if (quality > 0.0)
		return TerrainParallaxSoftShadow(input, coords, mipLevels, L, sh0, ParallaxShadowIterations(quality * ParallaxPointShadowQualityScale), noise, params, sharedOffset);
	return 1.0;
}

/// Directional landscape shadow: evaluated once per pixel, with the full cell budget.
float EvaluateTerrainDirectionalParallaxShadowMultiplier(PS_INPUT input, float2 coords, float mipLevels[6], float3 lightDirection, float quality, float noise, DisplacementParams params[6], StochasticOffsets sharedOffset, float sh0)
{
	if (quality > 0.0)
		return TerrainParallaxSoftShadow(input, coords, mipLevels, lightDirection, sh0, ParallaxShadowIterations(quality), noise, params, sharedOffset);
	return 1.0;
}

#endif  // EXTENDED_MATERIALS_TERRAIN_HLSLI
