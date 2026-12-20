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

// Height-sharpened weights for one tap, heightBlend > 1:
// pow(w * heightBlend^(HEIGHT_MULT * h), heightBlend), renormalized.
// When all heights are nearly equal the base weights come back unchanged, so pow() is not
// applied to vertex weights alone (which hardens triangle borders).
// logHeightBlend = log2(heightBlend), shared by every tap of a quad.
void SharpenTerrainWeights(float heightBlend, float logHeightBlend, float heights[6], float baseWeights[6], out float weights[6])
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
			float logWeight = log2(abs(baseWeights[j])) + (HEIGHT_MULT * heights[j]) * logHeightBlend;
			weights[j] = min(100, exp2(heightBlend * logWeight));
		}
		NormalizeTerrainWeights(weights);
	}
	else
	{
		CopyTerrainWeights(baseWeights, weights);
	}
}

// Normalized landscape weights for one tap, height-sharpened when heightBlend > 1,
// and the height they blend to.
void ProcessTerrainHeightWeights(float heightBlend, float4 w1, float2 w2, float heights[6], out float weights[6], out float totalHeight)
{
	float baseWeights[6];
	GetNormalizedTerrainWeights(w1, w2, baseWeights);

	[branch] if (heightBlend > 1.0)
	{
		SharpenTerrainWeights(heightBlend, log2(heightBlend), heights, baseWeights, weights);
	}
	else
	{
		CopyTerrainWeights(baseWeights, weights);
	}

	totalHeight = TerrainWeightedHeightSum(heights, weights);
}

// Four per-layer height vectors → one float4, matching four GetTerrainHeight calls.
// weights come from the last UV (tap 3).
// The vertex weights are normalized once for the quad. Without sharpening every tap blends
// with them; with it, each tap sharpens them by its own heights.
float4 FinishTerrainHeightQuadBlend(float heightBlend, float4 w1, float2 w2,
	float qh0[6], float qh1[6], float qh2[6], float qh3[6], out float weights[6])
{
	float baseWeights[6];
	GetNormalizedTerrainWeights(w1, w2, baseWeights);

	float4 result = 0.0;
	[branch] if (heightBlend > 1.0)
	{
		float logHeightBlend = log2(heightBlend);
		float tapWeights[6];
		SharpenTerrainWeights(heightBlend, logHeightBlend, qh0, baseWeights, tapWeights);
		result.x = TerrainWeightedHeightSum(qh0, tapWeights);
		SharpenTerrainWeights(heightBlend, logHeightBlend, qh1, baseWeights, tapWeights);
		result.y = TerrainWeightedHeightSum(qh1, tapWeights);
		SharpenTerrainWeights(heightBlend, logHeightBlend, qh2, baseWeights, tapWeights);
		result.z = TerrainWeightedHeightSum(qh2, tapWeights);
		SharpenTerrainWeights(heightBlend, logHeightBlend, qh3, baseWeights, weights);
		result.w = TerrainWeightedHeightSum(qh3, weights);
	}
	else
	{
		CopyTerrainWeights(baseWeights, weights);
		result = float4(TerrainWeightedHeightSum(qh0, weights), TerrainWeightedHeightSum(qh1, weights), TerrainWeightedHeightSum(qh2, weights), TerrainWeightedHeightSum(qh3, weights));
	}
	return result;
}

#if defined(TRUE_PBR)

// Pass fully scoped PBR::TerrainFlags; FXC does not expand macros inside `::`.
#	define EM_PBR_DISP_LAYER_SCALAR(N, TILEFLAG, TEX, WGT)                                                                    \
		[branch] if ((PBRFlags & (TILEFLAG)) != 0 && (WGT) > 0.01 && (WGT) * params[N].HeightScale >= layerGateThreshold)      \
		{                                                                                                                      \
			heights[N] = ScaleDisplacement(TerrainParallaxTexSample(TEX, coords, mipLevels[N], sharedOffset, N).x, params[N]); \
		}

#	define EM_PBR_DISP_LAYER_QUAD(N, TILEFLAG, TEX, WGT)                                                                        \
		[branch] if ((PBRFlags & (TILEFLAG)) != 0 && (WGT) > 0.01 && (WGT) * params[N].HeightScale >= layerGateThreshold)        \
		{                                                                                                                        \
			[unroll] for (uint k = 0; k < 4; k++)                                                                                \
				h4[k][N] = ScaleDisplacement(TerrainParallaxTexSample(TEX, uvs[k], mipLevels[N], sharedOffset, N).x, params[N]); \
		}

#	define EM_PBR_DISP_FOREACH(M)                                                           \
		M(0, PBR::TerrainFlags::LandTile0HasDisplacement, TexLandDisplacement0Sampler, w1.x) \
		M(1, PBR::TerrainFlags::LandTile1HasDisplacement, TexLandDisplacement1Sampler, w1.y) \
		M(2, PBR::TerrainFlags::LandTile2HasDisplacement, TexLandDisplacement2Sampler, w1.z) \
		M(3, PBR::TerrainFlags::LandTile3HasDisplacement, TexLandDisplacement3Sampler, w1.w) \
		M(4, PBR::TerrainFlags::LandTile4HasDisplacement, TexLandDisplacement4Sampler, w2.x) \
		M(5, PBR::TerrainFlags::LandTile5HasDisplacement, TexLandDisplacement5Sampler, w2.y)

float GetTerrainHeight(float screenNoise, PS_INPUT input, float2 coords, float mipLevels[6], DisplacementParams params[6], float blendFactor, float4 w1, float2 w2,
	StochasticOffsets sharedOffset,
	out float weights[6])
{
	float heightBlend = 1 + blendFactor * HEIGHT_POWER;
	float layerGateThreshold = TerrainLayerGateThreshold(heightBlend, w1, w2, params);
	float heights[6] = { 0, 0, 0, 0, 0, 0 };

	EM_PBR_DISP_FOREACH(EM_PBR_DISP_LAYER_SCALAR)

	float total = 0.0;
	ProcessTerrainHeightWeights(heightBlend, w1, w2, heights, weights, total);
	return total;
}

float4 GetTerrainHeightQuadRayMarch(float screenNoise, PS_INPUT input,
	float2 u0, float2 u1, float2 u2, float2 u3,
	float mipLevels[6], DisplacementParams params[6], float blendFactor, float4 w1, float2 w2,
	StochasticOffsets sharedOffset,
	out float weights[6])
{
	float heightBlend = 1 + blendFactor * HEIGHT_POWER;
	float layerGateThreshold = TerrainLayerGateThreshold(heightBlend, w1, w2, params);
	float2 uvs[4] = { u0, u1, u2, u3 };
	float h4[4][6];
	[unroll] for (uint qi = 0; qi < 4; qi++)
		[unroll] for (uint lj = 0; lj < 6; lj++)
			h4[qi][lj] = 0;

	EM_PBR_DISP_FOREACH(EM_PBR_DISP_LAYER_QUAD)

	return FinishTerrainHeightQuadBlend(heightBlend, w1, w2, h4[0], h4[1], h4[2], h4[3], weights);
}

#	undef EM_PBR_DISP_LAYER_SCALAR
#	undef EM_PBR_DISP_LAYER_QUAD
#	undef EM_PBR_DISP_FOREACH

#else

#	define EM_LEGACY_LAYER_SCALAR(N, THFLAG, THSAMPLER, COLSAMPLER, WGT)                                                                 \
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

#	define EM_LEGACY_LAYER_QUAD(N, THFLAG, THSAMPLER, COLSAMPLER, WGT)                                                                     \
		if ((WGT) > 0.01 && (WGT) * params[N].HeightScale >= layerGateThreshold) {                                                          \
			[branch] if ((Permutation::ExtraFeatureDescriptor & (THFLAG)) != 0)                                                             \
			{                                                                                                                               \
				[unroll] for (uint k = 0; k < 4; k++)                                                                                       \
					h4[k][N] = ScaleDisplacement(TerrainParallaxTexSample(THSAMPLER, uvs[k], mipLevels[N], sharedOffset, N).x, params[N]);  \
			}                                                                                                                               \
			else                                                                                                                            \
			{                                                                                                                               \
				[unroll] for (uint k = 0; k < 4; k++)                                                                                       \
					h4[k][N] = ScaleDisplacement(TerrainParallaxTexSample(COLSAMPLER, uvs[k], mipLevels[N], sharedOffset, N).w, params[N]); \
			}                                                                                                                               \
		}

#	define EM_LEGACY_FOREACH(M)                                                                                        \
		M(0, Permutation::ExtraFeatureFlags::THLand0HasDisplacement, TexLandTHDisp0Sampler, TexColorSampler, w1.x)      \
		M(1, Permutation::ExtraFeatureFlags::THLand1HasDisplacement, TexLandTHDisp1Sampler, TexLandColor2Sampler, w1.y) \
		M(2, Permutation::ExtraFeatureFlags::THLand2HasDisplacement, TexLandTHDisp2Sampler, TexLandColor3Sampler, w1.z) \
		M(3, Permutation::ExtraFeatureFlags::THLand3HasDisplacement, TexLandTHDisp3Sampler, TexLandColor4Sampler, w1.w) \
		M(4, Permutation::ExtraFeatureFlags::THLand4HasDisplacement, TexLandTHDisp4Sampler, TexLandColor5Sampler, w2.x) \
		M(5, Permutation::ExtraFeatureFlags::THLand5HasDisplacement, TexLandTHDisp5Sampler, TexLandColor6Sampler, w2.y)

float GetTerrainHeight(float screenNoise, PS_INPUT input, float2 coords, float mipLevels[6], DisplacementParams params[6], float blendFactor, float4 w1, float2 w2,
	StochasticOffsets sharedOffset,
	out float weights[6])
{
	float heightBlend = 1 + blendFactor * HEIGHT_POWER;
	float layerGateThreshold = TerrainLayerGateThreshold(heightBlend, w1, w2, params);
	float heights[6] = { 0, 0, 0, 0, 0, 0 };

	EM_LEGACY_FOREACH(EM_LEGACY_LAYER_SCALAR)

	float total = 0.0;
	ProcessTerrainHeightWeights(heightBlend, w1, w2, heights, weights, total);
	return total;
}

float4 GetTerrainHeightQuadRayMarch(float screenNoise, PS_INPUT input,
	float2 u0, float2 u1, float2 u2, float2 u3,
	float mipLevels[6], DisplacementParams params[6], float blendFactor, float4 w1, float2 w2,
	StochasticOffsets sharedOffset,
	out float weights[6])
{
	float heightBlend = 1 + blendFactor * HEIGHT_POWER;
	float layerGateThreshold = TerrainLayerGateThreshold(heightBlend, w1, w2, params);
	float2 uvs[4] = { u0, u1, u2, u3 };
	float h4[4][6];
	[unroll] for (uint qi = 0; qi < 4; qi++)
		[unroll] for (uint lj = 0; lj < 6; lj++)
			h4[qi][lj] = 0;

	EM_LEGACY_FOREACH(EM_LEGACY_LAYER_QUAD)

	return FinishTerrainHeightQuadBlend(heightBlend, w1, w2, h4[0], h4[1], h4[2], h4[3], weights);
}

#	undef EM_LEGACY_LAYER_SCALAR
#	undef EM_LEGACY_LAYER_QUAD
#	undef EM_LEGACY_FOREACH

#endif
#if defined(TRUE_PBR)
static const uint TERRAIN_DISPLACEMENT_MASK = (1u << 6u) | (1u << 7u) | (1u << 8u) | (1u << 9u) | (1u << 10u) | (1u << 11u);
#endif
#define TERRAIN_HEIGHT_AT(COORDS, MIP, QUALITY, WEIGHTS) \
	GetTerrainHeight(noise, input, COORDS, MIP, params, 0.0, input.LandBlendWeights1, input.LandBlendWeights2.xy, sharedOffset, WEIGHTS)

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

// Point lights run once per light, so they keep a single tap.
static const uint TerrainPointShadowTapCount = 1;

bool ComputeTerrainParallaxShadowBaseHeight(PS_INPUT input, float2 coords, float mipLevels[6], float quality, float noise, DisplacementParams params[6], StochasticOffsets sharedOffset, out float sh0)
{
	sh0 = 0.0;
	if (!TerrainHasAnyDisplacement())
		return false;

	float weights[6] = { 0, 0, 0, 0, 0, 0 };
	sh0 = TERRAIN_HEIGHT_AT(coords, mipLevels, quality, weights);
	return true;
}

// Soft shadow along light L, marched like the object path: up to four taps toward the
// light, weighted like the object path (ParallaxShadowTapWeights) so terrain and meshes match.
float TerrainParallaxSoftShadow(PS_INPUT input, float2 coords, float mipLevels[6], float3 L, float sh0, uint tapCount, float4 tapWeights, float noise, DisplacementParams params[6], StochasticOffsets sharedOffset)
{
	float2 rayDir = L.xy * 0.1;
	float4 multipliers = rcp(float4(1, 2, 3, 4) + noise);
	float occlusion = 0.0;
	[unroll] for (uint i = 0; i < 4; i++)
	{
		[branch] if (i < tapCount)
		{
			float heights[6] = { 0, 0, 0, 0, 0, 0 };
			float shi = TERRAIN_HEIGHT_AT(coords + rayDir * multipliers[i], mipLevels, 1.0, heights);
			occlusion += max(0, shi - sh0) * tapWeights[i];
		}
	}
	return 1.0 - saturate(occlusion);
}

float GetParallaxSoftShadowMultiplierTerrain(PS_INPUT input, float2 coords, float mipLevel[6], float3 L, float sh0, float quality, float noise, DisplacementParams params[6], StochasticOffsets sharedOffset)
{
	if (quality > 0.0)
		return TerrainParallaxSoftShadow(input, coords, mipLevel, L, sh0, TerrainPointShadowTapCount, ShadowIntensity * float4(4, 0, 0, 0), noise, params, sharedOffset);
	return 1.0;
}

// Directional shadow is evaluated once per pixel, so it uses the full object-path tap count.
float EvaluateTerrainDirectionalParallaxShadowMultiplier(PS_INPUT input, float2 coords, float mipLevels[6], float3 lightDirection, float quality, float farFade, float noise, DisplacementParams params[6], StochasticOffsets sharedOffset, float sh0)
{
	if (quality > 0.0)
		return TerrainParallaxSoftShadow(input, coords, mipLevels, lightDirection, sh0, ParallaxShadowTapCount(quality), ParallaxShadowTapWeights(quality, farFade), noise, params, sharedOffset);
	return 1.0;
}

#undef TERRAIN_HEIGHT_AT

#endif  // EXTENDED_MATERIALS_TERRAIN_HLSLI
