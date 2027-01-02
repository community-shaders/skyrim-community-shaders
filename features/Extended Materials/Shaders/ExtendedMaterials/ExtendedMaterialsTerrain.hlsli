// Landscape height sampling and blending (namespace ExtendedMaterials, LANDSCAPE).

#ifndef EXTENDED_MATERIALS_TERRAIN_HLSLI
#define EXTENDED_MATERIALS_TERRAIN_HLSLI

// A quad's landscape layers: the engine's six, and where a page's texel is blended also the two that LandscapeSeams borrows
// from neighbouring quads (weights in LandBlendWeights2.zw). Both sides of a quad border then blend the same textures with
// the same weights by the same heights. A page's texel is blended in the bakes, and in the draws that stand in for a missing page.
#if defined(EM_VT_BAKE) || defined(EM_TERRAIN_VT_DIRECT)
#	define EM_TERRAIN_BORROWED_LAYERS
#	define EM_TERRAIN_LAYERS 8
#	define EM_TERRAIN_WEIGHTS2 float4
#	define EM_TERRAIN_WEIGHTS2_SWIZZLE xyzw
#else
#	define EM_TERRAIN_LAYERS 6
#	define EM_TERRAIN_WEIGHTS2 float2
#	define EM_TERRAIN_WEIGHTS2_SWIZZLE xy
#endif

#if !defined(TRUE_PBR)
// The mip of a legacy layer's height: its own height map when it has one, else its colour's alpha.
float GetTerrainLayerMipLevel(float2 coords, bool hasHeightMap, Texture2D<float4> heightMap, Texture2D<float4> color)
{
	float mipLevel;
	[branch] if (hasHeightMap) mipLevel = GetMipLevel(coords, heightMap);
	else mipLevel = GetMipLevel(coords, color);
	return mipLevel;
}
#endif

#if defined(EM_TERRAIN_BORROWED_LAYERS)
// The mip of a borrowed layer's height, from its height map or its colour's alpha.
float GetBorrowedLayerMipLevel(float2 coords, uint extra)
{
	float mipLevel = 0.0;
	[branch] if (LandscapeSeams::HasFlag(LandscapeSeams::FlagDisplacement, extra)) mipLevel = GetMipLevel(coords, LandscapeSeams::DisplacementOf(extra));
#	if !defined(TRUE_PBR)
	else mipLevel = GetMipLevel(coords, LandscapeSeams::ColorOf(extra));
#	endif
	return mipLevel;
}
#endif

// Each layer's mip from the size of the texture its height is read from. The layers' textures differ in size, and with
// texture streaming each holds its own mip window, so one layer's mip read another layer's window at the wrong detail.
// maxTexDim is the base colour's largest side.
void InitializeTerrainMipLevels(float2 coords, out float mipLevels[EM_TERRAIN_LAYERS], out float maxTexDim)
{
	float2 textureDims;
	TexColorSampler.GetDimensions(textureDims.x, textureDims.y);
	maxTexDim = max(textureDims.x, textureDims.y);
#if defined(TRUE_PBR)
	mipLevels[0] = GetMipLevel(coords, TexLandDisplacement0Sampler);
	mipLevels[1] = GetMipLevel(coords, TexLandDisplacement1Sampler);
	mipLevels[2] = GetMipLevel(coords, TexLandDisplacement2Sampler);
	mipLevels[3] = GetMipLevel(coords, TexLandDisplacement3Sampler);
	mipLevels[4] = GetMipLevel(coords, TexLandDisplacement4Sampler);
	mipLevels[5] = GetMipLevel(coords, TexLandDisplacement5Sampler);
#else
	const uint flags = TERRAIN_HELPER_FLAGS;
	mipLevels[0] = (flags & Permutation::ExtraFeatureFlags::THLand0HasDisplacement) != 0 ? GetMipLevel(coords, TexLandTHDisp0Sampler) : GetMipLevelFromDims(coords, textureDims);
	mipLevels[1] = GetTerrainLayerMipLevel(coords, (flags & Permutation::ExtraFeatureFlags::THLand1HasDisplacement) != 0, TexLandTHDisp1Sampler, TexLandColor2Sampler);
	mipLevels[2] = GetTerrainLayerMipLevel(coords, (flags & Permutation::ExtraFeatureFlags::THLand2HasDisplacement) != 0, TexLandTHDisp2Sampler, TexLandColor3Sampler);
	mipLevels[3] = GetTerrainLayerMipLevel(coords, (flags & Permutation::ExtraFeatureFlags::THLand3HasDisplacement) != 0, TexLandTHDisp3Sampler, TexLandColor4Sampler);
	mipLevels[4] = GetTerrainLayerMipLevel(coords, (flags & Permutation::ExtraFeatureFlags::THLand4HasDisplacement) != 0, TexLandTHDisp4Sampler, TexLandColor5Sampler);
	mipLevels[5] = GetTerrainLayerMipLevel(coords, (flags & Permutation::ExtraFeatureFlags::THLand5HasDisplacement) != 0, TexLandTHDisp5Sampler, TexLandColor6Sampler);
#endif
#if defined(EM_TERRAIN_BORROWED_LAYERS)
	mipLevels[6] = 0.0;
	mipLevels[7] = 0.0;
	[branch] if (LandscapeSeams::IsActive())
	{
		mipLevels[6] = GetBorrowedLayerMipLevel(coords, 0);
		mipLevels[7] = GetBorrowedLayerMipLevel(coords, 1);
	}
#endif
}

inline float4 TerrainParallaxTexSample(Texture2D tex, float2 uv, float mipLevel, StochasticOffsets sharedOffset, uint layerIndex)
{
#if defined(TERRAIN_VARIATION)
	return StochasticEffectParallax(tex, SampTerrainParallaxSampler, uv, mipLevel, sharedOffset);
#else
	return tex.SampleLevel(SampTerrainParallaxSampler, uv, mipLevel);
#endif
}

#include "ExtendedMaterials/ExtendedMaterialsTerrainBlend.hlsli"

#if !defined(TRUE_PBR)
// Alpha from which a texel is opaque: 255 in 8 bits.
#	define EM_TERRAIN_OPAQUE_ALPHA (254.5 / 255.0)
// Past the last mip of any texture, so sampling clamps to it. A streamed texture's window always ends in the file's last mip.
#	define EM_TERRAIN_LAST_MIP 15.0

/// Height in a legacy layer's diffuse alpha. A diffuse opaque down to its last mip holds none; read as height 1 it
/// would bury every layer it meets.
float TerrainColorHeight(Texture2D tex, float2 uv, float mipLevel, StochasticOffsets sharedOffset, uint layerIndex)
{
	float height = TerrainParallaxTexSample(tex, uv, mipLevel, sharedOffset, layerIndex).w;
	[branch] if (height >= EM_TERRAIN_OPAQUE_ALPHA)
	{
		if (tex.SampleLevel(SampTerrainParallaxSampler, uv, EM_TERRAIN_LAST_MIP).w >= EM_TERRAIN_OPAQUE_ALPHA)
			height = EM_TERRAIN_NEUTRAL_HEIGHT;
	}
	return height;
}
#endif

// Skip layers whose weight × HeightScale is below this fraction of the dominant layer.
// Only used for linear height blends; vertex weights fade smoothly before the gate trips.
static const float TERRAIN_LAYER_GATE_EPS = 0.02;

inline float TerrainMaxWeightedHeightScaleW(float4 w1, EM_TERRAIN_WEIGHTS2 w2, DisplacementParams params[EM_TERRAIN_LAYERS])
{
	float scale = max(params[0].HeightScale * w1.x, max(params[1].HeightScale * w1.y, max(params[2].HeightScale * w1.z,
																						  max(params[3].HeightScale * w1.w, max(params[4].HeightScale * w2.x, params[5].HeightScale * w2.y)))));
#if defined(EM_TERRAIN_BORROWED_LAYERS)
	scale = max(scale, max(params[6].HeightScale * w2.z, params[7].HeightScale * w2.w));
#endif
	return scale;
}

// Gate for march / secant / shadows (heightBlend ≤ 1). Height-sharpened passes keep every
// layer so small weights can still rise.
inline float TerrainLayerGateThreshold(float heightBlend, float4 w1, EM_TERRAIN_WEIGHTS2 w2, DisplacementParams params[EM_TERRAIN_LAYERS])
{
	return heightBlend <= 1.0 ? TERRAIN_LAYER_GATE_EPS * TerrainMaxWeightedHeightScaleW(w1, w2, params) : 0.0;
}

float TerrainWeightedHeightSum(float heights[EM_TERRAIN_LAYERS], float weights[EM_TERRAIN_LAYERS])
{
	float totalHeight = 0;
	[unroll] for (int i = 0; i < EM_TERRAIN_LAYERS; i++)
	{
		totalHeight += heights[i] * weights[i];
	}
	return totalHeight;
}

// Scales the layer weights to sum to 1.
void NormalizeTerrainWeights(inout float weights[EM_TERRAIN_LAYERS])
{
	float wsum = 0;
	[unroll] for (int i = 0; i < EM_TERRAIN_LAYERS; i++)
	{
		wsum += weights[i];
	}
	float invwsum = rcp(max(wsum, 1e-6));
	[unroll] for (int j = 0; j < EM_TERRAIN_LAYERS; j++)
	{
		weights[j] *= invwsum;
	}
}

// The landscape vertex weights w1, w2 as an array summing to 1.
void GetNormalizedTerrainWeights(float4 w1, EM_TERRAIN_WEIGHTS2 w2, out float weights[EM_TERRAIN_LAYERS])
{
	weights[0] = w1.x;
	weights[1] = w1.y;
	weights[2] = w1.z;
	weights[3] = w1.w;
	weights[4] = w2.x;
	weights[5] = w2.y;
#if defined(EM_TERRAIN_BORROWED_LAYERS)
	weights[6] = w2.z;
	weights[7] = w2.w;
#endif
	NormalizeTerrainWeights(weights);
}

void CopyTerrainWeights(float src[EM_TERRAIN_LAYERS], out float dst[EM_TERRAIN_LAYERS])
{
	[unroll] for (int i = 0; i < EM_TERRAIN_LAYERS; i++)
	{
		dst[i] = src[i];
	}
}

// The part of a landscape height blend that depends only on the vertex weights and blend factor.
// The POM march blends four taps per step with the same weights, so this is prepared once per
// pixel (PrepareTerrainHeightBlend) instead of once per step and tap.
struct TerrainHeightBlend
{
	float heightBlend;                        // 1 + blendFactor * HEIGHT_POWER; > 1 sharpens by height
	float logHeightBlend;                     // log2(heightBlend)
	float layerGateThreshold;                 // TerrainLayerGateThreshold of the raw vertex weights
	float baseWeights[EM_TERRAIN_LAYERS];     // vertex weights normalized to sum to 1
	float logBaseWeights[EM_TERRAIN_LAYERS];  // log2(abs(baseWeights)), read only when sharpening
};

TerrainHeightBlend PrepareTerrainHeightBlend(float blendFactor, float4 w1, EM_TERRAIN_WEIGHTS2 w2, DisplacementParams params[EM_TERRAIN_LAYERS])
{
	TerrainHeightBlend blend;
	blend.heightBlend = 1 + blendFactor * HEIGHT_POWER;
	blend.logHeightBlend = log2(blend.heightBlend);
	blend.layerGateThreshold = TerrainLayerGateThreshold(blend.heightBlend, w1, w2, params);
	GetNormalizedTerrainWeights(w1, w2, blend.baseWeights);
	[unroll] for (int i = 0; i < EM_TERRAIN_LAYERS; i++)
	{
		blend.logBaseWeights[i] = log2(abs(blend.baseWeights[i]));
	}
	return blend;
}

// Height-sharpened weights for one tap, heightBlend > 1:
// pow(w * heightBlend^(HEIGHT_MULT * h), heightBlend), renormalized.
// When all heights are nearly equal the base weights come back unchanged, so pow() is not
// applied to vertex weights alone (which hardens triangle borders).
void SharpenTerrainWeights(TerrainHeightBlend blend, float heights[EM_TERRAIN_LAYERS], out float weights[EM_TERRAIN_LAYERS])
{
	float hMin = heights[0];
	float hMax = heights[0];
	[unroll] for (int i = 1; i < EM_TERRAIN_LAYERS; i++)
	{
		hMin = min(hMin, heights[i]);
		hMax = max(hMax, heights[i]);
	}

	[branch] if ((hMax - hMin) > 1e-3)
	{
		// pow(w * heightBlend^(HEIGHT_MULT * h), heightBlend)
		// = exp2(heightBlend * (log2(w) + HEIGHT_MULT * h * log2(heightBlend)))
		[unroll] for (int j = 0; j < EM_TERRAIN_LAYERS; j++)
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

// Normalized landscape weights for one tap, height-sharpened when heightBlend > 1, and the height they blend to.
// Sharpened, the height is the log-sum-exp of the sharpening logits log2(w) + c h, normalized so equal heights
// keep their height: the dominant layer's height where one wins, and continuous where layers swap. The
// sharpened weights' own weighted height steps by log2(wB / wA) / c there, and the step casts a crack-like shadow.
void ProcessTerrainHeightWeights(TerrainHeightBlend blend, float heights[EM_TERRAIN_LAYERS], out float weights[EM_TERRAIN_LAYERS], out float totalHeight)
{
	[branch] if (blend.heightBlend > 1.0)
	{
		SharpenTerrainWeights(blend, heights, weights);
		const float c = HEIGHT_MULT * blend.logHeightBlend;
		float logits[EM_TERRAIN_LAYERS];
		float m = -1e30;
		[unroll] for (int i = 0; i < EM_TERRAIN_LAYERS; i++)
		{
			logits[i] = max(blend.logBaseWeights[i], -64.0) + c * heights[i];
			m = max(m, logits[i]);
		}
		float sum = 0.0;
		float norm = 0.0;
		[unroll] for (int j = 0; j < EM_TERRAIN_LAYERS; j++)
		{
			sum += exp2(blend.heightBlend * (logits[j] - m));
			norm += exp2(blend.heightBlend * max(blend.logBaseWeights[j], -64.0));
		}
		totalHeight = (m + (log2(sum) - log2(max(norm, 1e-30))) * rcp(blend.heightBlend)) * rcp(max(c, 1e-6));
	}
	else
	{
		CopyTerrainWeights(blend.baseWeights, weights);
		totalHeight = TerrainWeightedHeightSum(heights, weights);
	}
}

// Per-layer height fetches for the six landscape layers. Texture registers cannot be indexed
// by a loop variable, so EM_TERRAIN_FOREACH_LAYER(M) expands M once per layer with that layer's
// textures and vertex weight. A layer is fetched only when its weight passes the 0.01 floor and
// the layer gate; otherwise its height stays 0.
// TRUE_PBR reads the PBR displacement maps of tiles that have one. The legacy path reads the
// Terrain Helper displacement map when the permutation has it, else the color map's alpha.
#if defined(TRUE_PBR)

#	define EM_TERRAIN_LAYER_SCALAR(N, TILEFLAG, TEX, WGT)                                                                     \
		[branch] if ((PBRFlags & (TILEFLAG)) != 0 && (WGT) > 0.01 && (WGT) * params[N].HeightScale >= layerGateThreshold)      \
		{                                                                                                                      \
			heights[N] = ScaleDisplacement(TerrainParallaxTexSample(TEX, coords, mipLevels[N], sharedOffset, N).x, params[N]); \
		}

#	define EM_TERRAIN_FOREACH_LAYER(M)                                                      \
		M(0, PBR::TerrainFlags::LandTile0HasDisplacement, TexLandDisplacement0Sampler, w1.x) \
		M(1, PBR::TerrainFlags::LandTile1HasDisplacement, TexLandDisplacement1Sampler, w1.y) \
		M(2, PBR::TerrainFlags::LandTile2HasDisplacement, TexLandDisplacement2Sampler, w1.z) \
		M(3, PBR::TerrainFlags::LandTile3HasDisplacement, TexLandDisplacement3Sampler, w1.w) \
		M(4, PBR::TerrainFlags::LandTile4HasDisplacement, TexLandDisplacement4Sampler, w2.x) \
		M(5, PBR::TerrainFlags::LandTile5HasDisplacement, TexLandDisplacement5Sampler, w2.y)

#else

#	define EM_TERRAIN_LAYER_SCALAR(N, THFLAG, THSAMPLER, COLSAMPLER, WGT)                                                               \
		if ((WGT) > 0.01 && (WGT) * params[N].HeightScale >= layerGateThreshold) {                                                       \
			[branch] if ((TERRAIN_HELPER_FLAGS & (THFLAG)) != 0)                                                                         \
			{                                                                                                                            \
				heights[N] = ScaleDisplacement(TerrainParallaxTexSample(THSAMPLER, coords, mipLevels[N], sharedOffset, N).x, params[N]); \
			}                                                                                                                            \
			else                                                                                                                         \
			{                                                                                                                            \
				heights[N] = ScaleDisplacement(TerrainColorHeight(COLSAMPLER, coords, mipLevels[N], sharedOffset, N), params[N]);        \
			}                                                                                                                            \
		}

#	define EM_TERRAIN_FOREACH_LAYER(M)                                                                                 \
		M(0, Permutation::ExtraFeatureFlags::THLand0HasDisplacement, TexLandTHDisp0Sampler, TexColorSampler, w1.x)      \
		M(1, Permutation::ExtraFeatureFlags::THLand1HasDisplacement, TexLandTHDisp1Sampler, TexLandColor2Sampler, w1.y) \
		M(2, Permutation::ExtraFeatureFlags::THLand2HasDisplacement, TexLandTHDisp2Sampler, TexLandColor3Sampler, w1.z) \
		M(3, Permutation::ExtraFeatureFlags::THLand3HasDisplacement, TexLandTHDisp3Sampler, TexLandColor4Sampler, w1.w) \
		M(4, Permutation::ExtraFeatureFlags::THLand4HasDisplacement, TexLandTHDisp4Sampler, TexLandColor5Sampler, w2.x) \
		M(5, Permutation::ExtraFeatureFlags::THLand5HasDisplacement, TexLandTHDisp5Sampler, TexLandColor6Sampler, w2.y)

#endif

#if defined(EM_TERRAIN_BORROWED_LAYERS)
// The borrowed layers' heights, from the same sources as the engine layers'.
#	if defined(TRUE_PBR)
#		define EM_TERRAIN_BORROWED_COLOR_HEIGHT(N, INDEX)
#	else
#		define EM_TERRAIN_BORROWED_COLOR_HEIGHT(N, INDEX)                                                                                            \
			else                                                                                                                                      \
			{                                                                                                                                         \
				heights[N] = ScaleDisplacement(TerrainColorHeight(LandscapeSeams::ColorOf(INDEX), coords, mipLevels[N], sharedOffset, N), params[N]); \
			}
#	endif
#	define EM_TERRAIN_BORROWED_LAYER(N, INDEX, WGT)                                                                                                                 \
		[branch] if ((WGT) > 0.01 && (WGT) * params[N].HeightScale >= layerGateThreshold)                                                                            \
		{                                                                                                                                                            \
			[branch] if (LandscapeSeams::HasFlag(LandscapeSeams::FlagDisplacement, INDEX))                                                                           \
			{                                                                                                                                                        \
				heights[N] = ScaleDisplacement(TerrainParallaxTexSample(LandscapeSeams::DisplacementOf(INDEX), coords, mipLevels[N], sharedOffset, N).x, params[N]); \
			}                                                                                                                                                        \
			EM_TERRAIN_BORROWED_COLOR_HEIGHT(N, INDEX)                                                                                                               \
		}
#endif

/// Blended landscape height at coords with a prepared blend (PrepareTerrainHeightBlend of the same w1, w2).
float GetTerrainHeightPrepared(float screenNoise, PS_INPUT input, float2 coords, float mipLevels[EM_TERRAIN_LAYERS], DisplacementParams params[EM_TERRAIN_LAYERS], TerrainHeightBlend blend, float4 w1, EM_TERRAIN_WEIGHTS2 w2,
	StochasticOffsets sharedOffset,
	out float weights[EM_TERRAIN_LAYERS])
{
	float layerGateThreshold = blend.layerGateThreshold;
	float heights[EM_TERRAIN_LAYERS];
	[unroll] for (uint i = 0; i < EM_TERRAIN_LAYERS; i++)
		heights[i] = 0.0;

	EM_TERRAIN_FOREACH_LAYER(EM_TERRAIN_LAYER_SCALAR)
#if defined(EM_TERRAIN_BORROWED_LAYERS)
	EM_TERRAIN_BORROWED_LAYER(6, 0, w2.z)
	EM_TERRAIN_BORROWED_LAYER(7, 1, w2.w)
#endif

	float total = 0.0;
	ProcessTerrainHeightWeights(blend, heights, weights, total);
	return total;
}

float GetTerrainHeight(float screenNoise, PS_INPUT input, float2 coords, float mipLevels[EM_TERRAIN_LAYERS], DisplacementParams params[EM_TERRAIN_LAYERS], float blendFactor, float4 w1, EM_TERRAIN_WEIGHTS2 w2,
	StochasticOffsets sharedOffset,
	out float weights[EM_TERRAIN_LAYERS])
{
	return GetTerrainHeightPrepared(screenNoise, input, coords, mipLevels, params, PrepareTerrainHeightBlend(blendFactor, w1, w2, params), w1, w2, sharedOffset, weights);
}

#undef EM_TERRAIN_LAYER_SCALAR
#undef EM_TERRAIN_FOREACH_LAYER

/// The march's height units: normalized height = raw blended height * heightNorm + 0.5, and
/// maxHeight UV of parallax per normalized unit (0.1 per raw unit).
struct TerrainHeightUnits
{
	float scale;
	float heightNorm;
	float maxHeight;
};

TerrainHeightUnits GetTerrainHeightUnits(float4 w1, EM_TERRAIN_WEIGHTS2 w2, DisplacementParams params[EM_TERRAIN_LAYERS])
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

/// The pixel's mapping from landscape UV into the terrain virtual texture's height layer, set once per pixel by
/// InitTerrainParallax and read by the view trace and the parallax shadows.
struct TerrainParallaxView
{
	float2x2 uvToWorld;  // world xy per landscape UV
	float2 uv0;          // the pixel's undisplaced UV
	float2 world0;       // its absolute world xy
	float heightScale;   // the pixel's HeightScale before TruePBR layer scales
	float level;         // the virtual texture mip the pixel's colour samples (TerrainVT::MipLevel)
	uint heightMip;      // the one mip parallax reads heights from (geometric-mean footprint, rounded)
	bool valid;
	float viewHitRaw;  // raw height where the view trace met the surface, when viewHit
	bool viewHit;      // the view trace hit at the pixel's final UV
};

static TerrainParallaxView terrainParallax = (TerrainParallaxView)0;
#if defined(EM_TERRAIN_VT_LAND)
static TerrainVT::HeightPage terrainHeightPage = TerrainVT::NoHeightPage();
#endif

/// Sets terrainParallax for this pixel. Takes derivatives, so call it in uniform control flow before any
/// landscape trace. heightScale is the pixel's HeightScale before TruePBR layer scales.
void InitTerrainParallax(PS_INPUT input, float2 uv0, float heightScale)
{
	TerrainParallaxView view = (TerrainParallaxView)0;
	const float2 duvx = ddx(uv0);
	const float2 duvy = ddy(uv0);
	const float2 dwx = ddx(input.WorldPosition.xy);
	const float2 dwy = ddy(input.WorldPosition.xy);
	// Landscape UV is affine in world xy over a triangle and a quad's derivatives come from one
	// triangle, so world = world0 + M (uv - uv0) holds exactly, with M [duvx duvy] = [dwx dwy].
	const float det = duvx.x * duvy.y - duvy.x * duvx.y;
	const bool invertible = abs(det) > 1e-20;
	view.uvToWorld = mul(float2x2(dwx.x, dwy.x, dwx.y, dwy.y), float2x2(duvy.y, -duvy.x, -duvx.y, duvx.x) * rcp(invertible ? det : 1.0));
	view.uv0 = uv0;
	view.world0 = input.WorldPosition.xy + FrameBuffer::CameraPosAdjust.xy;
	view.heightScale = heightScale;
#if defined(EM_TERRAIN_VT_LAND)
	view.level = TerrainVT::MipLevel(dwx, dwy);
	// The trace walks along the major axis, so the height mip follows the footprint area (sqrt of the axes) rather than
	// the colour's anisotropic minor axis: at grazing views that halves or quarters the samples for the same shape.
	view.heightMip = (uint)round(TerrainVT::FootprintMip(sqrt(length(dwx) * length(dwy))));
	view.valid = invertible;
#endif
	terrainParallax = view;
}

/// Absolute world xy of landscape UV uv on the pixel's surface plane.
float2 TerrainParallaxWorld(float2 uv)
{
	return terrainParallax.world0 + mul(terrainParallax.uvToWorld, uv - terrainParallax.uv0);
}

/// Raw blended height at absolute world xy, at the pixel's HeightScale. The page holds it at HeightScale 1;
/// scaling afterwards differs from blending scaled heights only in how far heights sharpen the blend.
/// One mip (heightMip), no mip blend: the offset it drives moves texels by a fraction of one.
float TerrainParallaxRaw(float2 world)
{
#if defined(EM_TERRAIN_VT_LAND)
	return TerrainVT::SampleHeightAt(world, terrainParallax.heightMip, terrainHeightPage) * terrainParallax.heightScale;
#else
	return 0.0;
#endif
}

/// World units per height texel at the pixel's mip.
float TerrainParallaxTexel()
{
#if defined(EM_TERRAIN_VT_LAND)
	return EM_VT_TEXEL0 * exp2((float)terrainParallax.heightMip);
#else
	return 1.0;
#endif
}

/// Samples the landscape view trace takes at most, and the height texels between samples. The height mip follows the
/// pixel footprint, so a texel is about a pixel: a top-down ray spans a few and takes as few as two samples, and a
/// ray longer than the budget reads a coarser mip instead (the detail lost there is compressed below a pixel).
static const float TerrainTraceSamples = 12.0;
static const float TerrainTraceStride = 4.0;

/// Parameter s in [0, 1] where the view ray from world `start` (normalized height 1) to `start + delta` (height 0)
/// first meets the height field, walked one sample per TerrainTraceStride texels with the samples shifted by noise
/// (dithered into TAA, so no layering shows), then refined by bisection (only until a step spans half a texel)
/// and a secant step. The bracket closes at s = 1, the bottom of the height range. A ray within one texel reads one
/// height at its middle, where the crossing of a flat height field lies exactly. Coarsens terrainParallax.heightMip to fit the ray in TerrainTraceSamples;
/// the shadow reads the same mip, matching the height it starts from.
float TraceTerrainParallax(float2 start, float2 delta, float heightNorm, float noise)
{
#if defined(EM_TERRAIN_VT_LAND)
	const float rayTexels = length(delta) * rcp(TerrainParallaxTexel());
	[flatten] if (rayTexels > TerrainTraceStride * TerrainTraceSamples)
		terrainParallax.heightMip = min(terrainParallax.heightMip + (uint)ceil(log2(rayTexels / (TerrainTraceStride * TerrainTraceSamples))), EM_VT_MIPS - 1);
#endif
	const float texels = length(delta) * rcp(TerrainParallaxTexel());
	float s;
	[branch] if (texels < 1.0)
	{
		s = saturate(0.5 - TerrainParallaxRaw(start + delta * 0.5) * heightNorm);
	}
	else
	{
		const uint samples = (uint)clamp(ceil(texels * rcp(TerrainTraceStride)), 2.0, TerrainTraceSamples);
		const uint bisections = (uint)clamp(ceil(log2(texels * rcp((float)samples) * 2.0)), 0.0, (float)ParallaxTraceBisections);
		const float step = rcp((float)samples);
		float sLo = 0.0;
		float fLo = -1.0;
		float sHi = 1.0;
		float fHi = 0.0;
		// Two samples per iteration: both fetches are in flight before either is tested.
		[loop] for (uint k = 1; k <= samples; k += 2)
		{
			const float sa = (k - noise) * step;
			const float sb = (min(k + 1, samples) - noise) * step;
			const float fa = TerrainParallaxRaw(start + delta * sa) * heightNorm + 0.5 - (1.0 - sa);
			const float fb = TerrainParallaxRaw(start + delta * sb) * heightNorm + 0.5 - (1.0 - sb);
			[branch] if (fa >= 0.0)
			{
				sHi = sa;
				fHi = fa;
				break;
			}
			sLo = sa;
			fLo = fa;
			[branch] if (fb >= 0.0)
			{
				sHi = sb;
				fHi = fb;
				break;
			}
			sLo = sb;
			fLo = fb;
		}
		[loop] for (uint j = 0; j < bisections; j++)
		{
			const float sMid = 0.5 * (sLo + sHi);
			const float fMid = TerrainParallaxRaw(start + delta * sMid) * heightNorm + 0.5 - (1.0 - sMid);
			[flatten] if (fMid >= 0.0)
			{
				sHi = sMid;
				fHi = fMid;
			}
			else
			{
				sLo = sMid;
				fLo = fMid;
			}
		}
		s = lerp(sLo, sHi, saturate(-fLo * rcp(max(fHi - fLo, 1e-6))));
	}
	return s;
}

#if defined(TRUE_PBR)
static const uint TERRAIN_DISPLACEMENT_MASK = (1u << 6u) | (1u << 7u) | (1u << 8u) | (1u << 9u) | (1u << 10u) | (1u << 11u);
#endif

inline bool TerrainHasAnyDisplacement()
{
#if defined(TRUE_PBR)
	return (PBRFlags & TERRAIN_DISPLACEMENT_MASK) != 0;
#else
	return SharedData::extendedMaterialSettings.EnableTerrainParallax ||
	       (TERRAIN_HELPER_FLAGS & Permutation::ExtraFeatureFlags::THLandHasDisplacement) != 0;
#endif
}

inline float TerrainMaxWeightedHeightScale(PS_INPUT input, DisplacementParams params[EM_TERRAIN_LAYERS])
{
	return TerrainMaxWeightedHeightScaleW(input.LandBlendWeights1, input.LandBlendWeights2.EM_TERRAIN_WEIGHTS2_SWIZZLE, params);
}

/// Raw blended height at coords that the landscape shadows start from: the height layer there, or the view
/// trace's crossing when that is higher. The crossing lies on a chord between trace samples, below a convex
/// surface, so starting from it alone would shade the tops of bumps. False, and no parallax shadow, without one.
bool ComputeTerrainParallaxShadowBaseHeight(PS_INPUT input, float2 coords, float mipLevels[EM_TERRAIN_LAYERS], float quality, float noise, DisplacementParams params[EM_TERRAIN_LAYERS], StochasticOffsets sharedOffset, out float sh0)
{
	sh0 = TerrainParallaxRaw(TerrainParallaxWorld(coords));
	[flatten] if (terrainParallax.viewHit)
		sh0 = max(sh0, terrainParallax.viewHitRaw);
	return terrainParallax.valid && TerrainHasAnyDisplacement();
}

/// Landscape parallax soft shadow toward tangent-space light L from raw height sh0: jittered taps along the ray
/// through the height layer, one per TerrainTraceStride texels it crosses (a high sun's short ray takes two), at
/// most `iterations`.
float TerrainParallaxSoftShadow(PS_INPUT input, float2 coords, float mipLevels[EM_TERRAIN_LAYERS], float3 L, float sh0, uint iterations, float noise, DisplacementParams params[EM_TERRAIN_LAYERS], StochasticOffsets sharedOffset)
{
	const TerrainHeightUnits units = GetTerrainHeightUnits(input.LandBlendWeights1, input.LandBlendWeights2.EM_TERRAIN_WEIGHTS2_SWIZZLE, params);
	const float h0 = sh0 * units.heightNorm + 0.5;
	// The ray runs to the top of the height range.
	ParallaxShadowRay ray = MakeParallaxShadowRay(L, units.maxHeight, h0, 1.0, 0.0);
	const float2 w0 = TerrainParallaxWorld(coords);
	const float2 wRise = mul(terrainParallax.uvToWorld, ray.uvPerRise);
	ray.footprint = min(TerrainParallaxTexel() * rcp(max(length(wRise), 1e-6)), ParallaxShadowMaxFootprint);
	const uint taps = min(iterations, (uint)max(2.0, ceil(ray.riseMax * length(wRise) * rcp(TerrainParallaxTexel() * TerrainTraceStride))));
	float visibility = 1.0;
#if defined(EM_TERRAIN_VT_LAND)  // without the height layer terrainParallax.valid is false
	// Two taps per iteration, fetched together; a tap past `taps` counts as lit.
	[loop] for (uint k = 0; terrainParallax.valid && ray.riseMax > 1e-4 && k < taps; k += 2)
	{
		[unroll] for (uint i = 0; i < 2; i++)
		{
			const float t = (k + i + noise) * rcp((float)taps) * ray.riseMax;
			const float tap = ParallaxShadowTapVisibility(ray, h0, t, TerrainParallaxRaw(w0 + wRise * t) * units.heightNorm + 0.5);
			visibility = min(visibility, k + i < taps ? tap : 1.0);
		}
		[branch] if (visibility <= 0.0) break;
	}
#endif
	return ParallaxShadowFinish(visibility);
}

/// Point-light landscape shadow: runs once per light, so it gets the point-light cell budget.
float GetParallaxSoftShadowMultiplierTerrain(PS_INPUT input, float2 coords, float mipLevels[EM_TERRAIN_LAYERS], float3 L, float sh0, float quality, float noise, DisplacementParams params[EM_TERRAIN_LAYERS], StochasticOffsets sharedOffset)
{
	float shadow = 1.0;
	if (quality > 0.0)
		shadow = TerrainParallaxSoftShadow(input, coords, mipLevels, L, sh0, ParallaxShadowIterations(quality * ParallaxPointShadowQualityScale), noise, params, sharedOffset);
	return shadow;
}

/// Most taps the directional landscape shadow takes: the screen noise jitters them and TAA blends the rest.
static const uint TerrainShadowTaps = 6;

/// Directional landscape shadow: evaluated once per pixel, at most TerrainShadowTaps taps.
float EvaluateTerrainDirectionalParallaxShadowMultiplier(PS_INPUT input, float2 coords, float mipLevels[EM_TERRAIN_LAYERS], float3 lightDirection, float quality, float noise, DisplacementParams params[EM_TERRAIN_LAYERS], StochasticOffsets sharedOffset, float sh0)
{
	float shadow = 1.0;
	if (quality > 0.0)
		shadow = TerrainParallaxSoftShadow(input, coords, mipLevels, lightDirection, sh0, min(ParallaxShadowIterations(quality), TerrainShadowTaps), noise, params, sharedOffset);
	return shadow;
}

#endif  // EXTENDED_MATERIALS_TERRAIN_HLSLI
