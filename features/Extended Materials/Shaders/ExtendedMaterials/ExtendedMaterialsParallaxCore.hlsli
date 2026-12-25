#ifndef EXTENDED_MATERIALS_PARALLAX_CORE_HLSLI
#define EXTENDED_MATERIALS_PARALLAX_CORE_HLSLI

// Parallax occlusion mapping and parallax soft shadows for meshes and landscape, both traced
// through the height pyramid (ExtendedMaterialsHeightTrace.hlsli).
//
// View ray: it enters the height field at normalized height 1, at UV coords + V * minHeight,
// and leaves at height 0, maxHeight further along -V, where V is the tangent-space view
// direction with its slope softened (z * 0.7 + 0.3) to bound grazing offsets.
//
// EM_PARALLAX_CUSTOM_HEIGHT swaps the mesh height texture for a function the includer defines:
//   float  EMParallaxCustomHeight(float2 uv, float mip)
//       Raw height at uv, in the texture channel's units (AdjustDisplacementNormalized follows).
//   float2 EMParallaxCustomHeightBounds(float2 uv, float2 textureBounds)
//       Conservative raw (min, max) of EMParallaxCustomHeight over the pyramid cell at uv,
//       given textureBounds, the same range of the material's height texture there. A height
//       that only carves the texture (footprints in snow) keeps the texture's maximum, so the
//       trace still skips empty space as fast; the minimum only gates the shadow's early-out.
#if defined(LANDSCAPE) && defined(EM_PARALLAX_CUSTOM_HEIGHT)
#	error EM_PARALLAX_CUSTOM_HEIGHT has no landscape path
#endif

#if !defined(LANDSCAPE)

/// Normalized height of the mesh height source at uv.
float MeshParallaxHeight(float2 uv, float mip, Texture2D<float4> tex, SamplerState texSampler, uint channel, DisplacementParams params, bool applyMeshTV, StochasticOffsets meshOffset)
{
	float h;
#	if defined(EM_PARALLAX_CUSTOM_HEIGHT)
	h = EMParallaxCustomHeight(uv, mip);
#	else
#		if defined(TERRAIN_VARIATION)
	[branch] if (applyMeshTV)
		h = StochasticHeightChannel(tex, texSampler, uv, mip, channel, meshOffset);
	else
#		endif
		h = tex.SampleLevel(texSampler, uv, mip)[channel];
#	endif
	return AdjustDisplacementNormalized(h, params);
}

/// Normalized (min, max) of the mesh height source over the level-`level` cell at uv.
float2 MeshParallaxHeightBounds(float2 uv, uint level, uint slice, bool stochastic, DisplacementParams params, StochasticOffsets meshOffset)
{
	float2 raw = stochastic ? PyramidBoundsStochastic(slice, level, uv, meshOffset) : PyramidBounds(slice, level, uv);
#	if defined(EM_PARALLAX_CUSTOM_HEIGHT)
	raw = EMParallaxCustomHeightBounds(uv, raw);
#	endif
	const float a = AdjustDisplacementNormalized(raw.x, params);
	const float b = AdjustDisplacementNormalized(raw.y, params);
	return float2(min(a, b), max(a, b));
}

#	define EM_TRACE_SUFFIX Mesh
#	define EM_TRACE_PARAMS , uint slice, bool stochastic, float mip, Texture2D<float4> tex, SamplerState texSampler, uint channel, DisplacementParams params, bool applyMeshTV, StochasticOffsets meshOffset
#	define EM_TRACE_BOUNDS(UV, LEVEL) MeshParallaxHeightBounds(UV, LEVEL, slice, stochastic, params, meshOffset)
#	define EM_TRACE_HEIGHT(UV) MeshParallaxHeight(UV, mip, tex, texSampler, channel, params, applyMeshTV, meshOffset)
#	include "ExtendedMaterials/ExtendedMaterialsHeightTrace.hlsli"

inline bool MeshParallaxIsStochastic(bool applyMeshTV)
{
#	if defined(TERRAIN_VARIATION)
	return applyMeshTV;
#	else
	return false;
#	endif
}

/// Parallax-displaced UV of a mesh. heightSource is HeightSourceMeshParallax or
/// HeightSourceMeshEnvMask, the source whose pyramid matches tex and channel.
float2 GetParallaxCoords(float distance, float2 coords, float mipLevel, float3 viewDir, float3x3 tbn, float noise, Texture2D<float4> tex, SamplerState texSampler, uint channel, uint heightSource, DisplacementParams params, bool applyMeshTV, StochasticOffsets meshOffset, out float2 surfaceHeight)
{
	surfaceHeight = float2(0.5, 0.0);
	const float maxHeight = 0.1 * params.HeightScale;
	// One return: fxc reports an early return under [branch] here as an uninitialized variable (X4000).
	float2 result = coords;
	[branch] if (maxHeight > 1e-5)
	{
		float3 viewDirTS = normalize(mul(tbn, viewDir));
		viewDirTS.xy /= viewDirTS.z * 0.7 + 0.3 + params.FlattenAmount;
		const float2 start = coords + viewDirTS.xy * (0.5 * maxHeight);
		const float2 delta = -viewDirTS.xy * maxHeight;

		const uint slice = HeightPyramidSlice(heightSource);
		const bool stochastic = MeshParallaxIsStochastic(applyMeshTV);
		bool hit;
		const float s = TraceParallaxMarchMesh(start, delta, PyramidMinLevel(slice, mipLevel), PyramidTexelsPerUV(slice, mipLevel), hit,
			slice, stochastic, mipLevel, tex, texSampler, channel, params, applyMeshTV, meshOffset);

		surfaceHeight = float2(saturate(1.0 - s), hit ? smoothstep(0.0, 0.01, params.HeightScale) : 0.0);
		result = start + delta * s;
	}
	return result;
}

// https://advances.realtimerendering.com/s2006/Tatarchuk-POM.pdf
/// Parallax soft shadow of a mesh toward tangent-space light L, from raw height sh0 at coords
/// (read from the same source as the march; with EM_PARALLAX_CUSTOM_HEIGHT, from the custom height).
float GetParallaxSoftShadowMultiplier(float2 coords, float mipLevel, float3 L, float sh0, Texture2D<float4> tex, SamplerState texSampler, uint channel, uint heightSource, float quality, float noise, DisplacementParams params, bool applyMeshTV, StochasticOffsets meshOffset)
{
	// One return: fxc reports an early return under [branch] here as an uninitialized variable (X4000).
	float shadow = 1.0;
	[branch] if (quality > 0.0 && params.HeightScale > 1e-4)
	{
		const uint slice = HeightPyramidSlice(heightSource);
		const bool stochastic = MeshParallaxIsStochastic(applyMeshTV);
		const float h0 = AdjustDisplacementNormalized(sh0, params);
		const float hMax = MeshParallaxHeightBounds(coords, PyramidLevels - 1, slice, stochastic, params, meshOffset).y;
		const ParallaxShadowRay ray = MakeParallaxShadowRay(L, 0.1 * params.HeightScale, h0, hMax, rcp(PyramidTexelsPerUV(slice, mipLevel)));
		[branch] if (ray.riseMax > 1e-4)
		{
			const float visibility = TraceParallaxShadowMesh(coords, h0, ray, PyramidMinLevel(slice, mipLevel), ParallaxShadowIterations(quality), noise,
				slice, stochastic, mipLevel, tex, texSampler, channel, params, applyMeshTV, meshOffset);
			shadow = ParallaxShadowFinish(visibility);
		}
	}
	return shadow;
}

#else  // LANDSCAPE

/// Parallax-displaced UV of the landscape, and the height-blend weights at it.
float2 GetParallaxCoords(PS_INPUT input, float distance, float2 coords, float mipLevels[EM_TERRAIN_LAYERS], float3 viewDir, float3x3 tbn, float noise, DisplacementParams params[EM_TERRAIN_LAYERS],
	StochasticOffsets sharedOffset,
	out float2 surfaceHeight,
	out float weights[EM_TERRAIN_LAYERS])
{
	surfaceHeight = float2(0.5, 0.0);
	weights[0] = input.LandBlendWeights1.x;
	weights[1] = input.LandBlendWeights1.y;
	weights[2] = input.LandBlendWeights1.z;
	weights[3] = input.LandBlendWeights1.w;
	weights[4] = input.LandBlendWeights2.x;
	weights[5] = input.LandBlendWeights2.y;
#	if defined(EM_VT_BAKE)
	weights[6] = input.LandBlendWeights2.z;
	weights[7] = input.LandBlendWeights2.w;
#	endif

	const float nearBlendToFar = smoothstep(1024.0 * 1024.0, 2048.0 * 2048.0, distance * distance);
	// One return: fxc reports an early return under [branch] here as an uninitialized variable (X4000).
	float2 result = coords;
	[branch] if (nearBlendToFar < 1.0)
	{
		float3 viewDirTS = normalize(mul(tbn, viewDir));
		viewDirTS.xy /= viewDirTS.z * 0.7 + 0.3 + params[0].FlattenAmount;

		const float blendFactor = SharedData::extendedMaterialSettings.EnableHeightBlending ? sqrt(saturate(1 - nearBlendToFar)) : 0;
		const float4 w1 = lerp(input.LandBlendWeights1, smoothstep(0, 1, input.LandBlendWeights1), blendFactor);
		const EM_TERRAIN_WEIGHTS2 w2 = lerp(input.LandBlendWeights2.EM_TERRAIN_WEIGHTS2_SWIZZLE, smoothstep(0, 1, input.LandBlendWeights2.EM_TERRAIN_WEIGHTS2_SWIZZLE), blendFactor);
		const TerrainHeightBlend blend = PrepareTerrainHeightBlend(blendFactor, w1, w2, params);
		const TerrainHeightUnits units = GetTerrainHeightUnits(w1, w2, params);

		const float2 start = coords + viewDirTS.xy * (0.5 * units.maxHeight);
		const float2 delta = -viewDirTS.xy * units.maxHeight;
		// The terrain virtual texture's height layer is the landscape height field. Without it the surface stays
		// flat: s = 0.5 lands on coords.
		bool hit = false;
		float s = 0.5;
		[branch] if (terrainParallax.valid)
		{
			s = TraceTerrainParallax(TerrainParallaxWorld(start), mul(terrainParallax.uvToWorld, delta), units.heightNorm, noise);
			hit = true;
		}

		const float fade = nearBlendToFar * nearBlendToFar;
		// The crossing is the surface height at the returned UV, so the shadows start from it.
		terrainParallax.viewHit = hit && fade <= 0.0;
		terrainParallax.viewHitRaw = (0.5 - s) * rcp(units.heightNorm);
		surfaceHeight = float2(saturate(1.0 - s), hit ? (1.0 - fade) * smoothstep(0.0, 0.01, units.scale) : 0.0);
		result = lerp(start + delta * s, coords, fade);
#	if !defined(EM_TERRAIN_VT_LAND)
		// Height-blend weights at the displaced point. The terrain virtual texture bakes the blend per page,
		// so its pixels keep the vertex weights.
		GetTerrainHeightPrepared(noise, input, result, mipLevels, params, blend, w1, w2, sharedOffset, weights);
#	endif
	}
	return result;
}

#endif  // LANDSCAPE

#endif  // EXTENDED_MATERIALS_PARALLAX_CORE_HLSLI
