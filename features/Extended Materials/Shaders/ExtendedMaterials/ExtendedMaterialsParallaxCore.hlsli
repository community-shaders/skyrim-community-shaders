#ifndef EXTENDED_MATERIALS_PARALLAX_CORE_HLSLI
#define EXTENDED_MATERIALS_PARALLAX_CORE_HLSLI

// Parallax occlusion mapping and parallax soft shadows for meshes and landscape. A mesh's view and
// shadow rays are traced through the height texture's pyramid (ExtendedMaterialsHeightTrace.hlsli).
//
// View ray: it enters the height field at normalized height 1, at UV coords + V * minHeight,
// and leaves at height 0, maxHeight further along -V, where V is the tangent-space view
// direction with its slope softened (z * 0.7 + 0.3) to bound grazing offsets.

#if !defined(LANDSCAPE)

/// Normalized height of the mesh height source at uv.
float MeshParallaxHeight(float2 uv, float mip, Texture2D<float4> tex, SamplerState texSampler, uint channel, DisplacementParams params, bool applyMeshTV, StochasticOffsets meshOffset)
{
	float h;
#	if defined(TERRAIN_VARIATION)
	[branch] if (applyMeshTV)
		h = StochasticHeightChannel(tex, texSampler, uv, mip, channel, meshOffset);
	else
#	endif
		h = tex.SampleLevel(texSampler, uv, mip)[channel];
	return AdjustDisplacementNormalized(h, params);
}

/// Normalized (min, max) of the mesh height source over the level-`level` cell at uv.
float2 MeshParallaxHeightBounds(float2 uv, uint level, uint2 pyramid, bool stochastic, DisplacementParams params, StochasticOffsets meshOffset)
{
	const float2 raw = stochastic ? PyramidBoundsStochastic(pyramid, level, uv, meshOffset) : PyramidBounds(pyramid, level, uv);
	const float a = AdjustDisplacementNormalized(raw.x, params);
	const float b = AdjustDisplacementNormalized(raw.y, params);
	return float2(min(a, b), max(a, b));
}

#	define EM_TRACE_SUFFIX Mesh
#	define EM_TRACE_PARAMS , uint2 pyramid, bool stochastic, float mip, Texture2D<float4> tex, SamplerState texSampler, uint channel, DisplacementParams params, bool applyMeshTV, StochasticOffsets meshOffset
#	define EM_TRACE_BOUNDS(UV, LEVEL) MeshParallaxHeightBounds(UV, LEVEL, pyramid, stochastic, params, meshOffset)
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

/// TraceParallaxMarchMesh for a mesh without a pyramid (HasPyramid).
///
/// Even steps along the ray, not a walk over grid cells: without bounds to skip by, samples at cell borders
/// jump from one pixel to the next where a groove crosses the grid, which draws the groove's edge as a comb.
float MarchMeshParallax(float2 start, float2 delta, float mip, float2 textureDims, out bool hit, Texture2D<float4> tex, SamplerState texSampler, uint channel, DisplacementParams params, bool applyMeshTV, StochasticOffsets meshOffset)
{
	hit = false;
	const float rayTexels = length(delta * textureDims) * exp2(-max(mip, 0.0));
	const float rayCells = (abs(delta.x) + abs(delta.y)) * (float)(PyramidBaseCells >> PyramidMinLevel(textureDims, mip));
	const float stepLimit = clamp(ceil(rayCells), ParallaxMeshSteps, (float)ParallaxTraceMaxIterations);
	const uint steps = (uint)clamp(ceil(rayTexels * 0.5), 1.0, stepLimit);

	// The ray is above every height until it reaches the highest.
	const float top = MeshParallaxHeightBounds(start, PyramidLevels - 1, uint2(0, 0), false, params, meshOffset).y;
	const float sTop = saturate(1.0 - top);
	float sLo = sTop;
	float fLo = top - (1.0 - sTop);
	float sHi = 1.0;
	float fHi = 0.0;
	[loop] for (uint i = 1; i <= steps; i++)
	{
		const float si = lerp(sTop, 1.0, i / (float)steps);
		const float fi = MeshParallaxHeight(start + delta * si, mip, tex, texSampler, channel, params, applyMeshTV, meshOffset) - (1.0 - si);
		[branch] if (fi >= 0.0)
		{
			hit = true;
			sHi = si;
			fHi = fi;
			break;
		}
		sLo = si;
		fLo = fi;
	}

	float result = 1.0;
	[branch] if (hit)
	{
		// One sample near the secant's crossing, then the secant of the half that holds it.
		const float sMid = lerp(sLo, sHi, clamp(-fLo * rcp(max(fHi - fLo, 1e-6)), 0.1, 0.9));
		const float fMid = MeshParallaxHeight(start + delta * sMid, mip, tex, texSampler, channel, params, applyMeshTV, meshOffset) - (1.0 - sMid);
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
		result = lerp(sLo, sHi, saturate(-fLo * rcp(max(fHi - fLo, 1e-6))));
	}
	return result;
}

/// Parallax-displaced UV of a mesh, whose height is `channel` of tex. pyramid is tex and channel's (EM_MESH_HEIGHT_BOUNDS), or null.
float2 GetParallaxCoords(float distance, float2 coords, float mipLevel, float3 viewDir, float3x3 tbn, float noise, Texture2D<float4> tex, SamplerState texSampler, uint channel, uint2 pyramid, DisplacementParams params, bool applyMeshTV, StochasticOffsets meshOffset, out float2 surfaceHeight)
{
	surfaceHeight = float2(0.5, 0.0);
	const float maxHeight = 0.1 * params.HeightScale;
	float2 result = coords;
	[branch] if (maxHeight > 1e-5)
	{
		float3 viewDirTS = normalize(mul(tbn, viewDir));
		viewDirTS.xy /= viewDirTS.z * 0.7 + 0.3 + params.FlattenAmount;
		const float2 start = coords + viewDirTS.xy * (0.5 * maxHeight);
		const float2 delta = -viewDirTS.xy * maxHeight;

		float2 textureDims;
		tex.GetDimensions(textureDims.x, textureDims.y);
		bool hit;
		float s;
		[branch] if (HasPyramid(pyramid))
			s = TraceParallaxMarchMesh(start, delta, PyramidMinLevel(textureDims, mipLevel), PyramidTexelsPerUV(textureDims, mipLevel), hit,
				pyramid, MeshParallaxIsStochastic(applyMeshTV), mipLevel, tex, texSampler, channel, params, applyMeshTV, meshOffset);
		else s = MarchMeshParallax(start, delta, mipLevel, textureDims, hit, tex, texSampler, channel, params, applyMeshTV, meshOffset);

		surfaceHeight = float2(saturate(1.0 - s), hit ? smoothstep(0.0, 0.01, params.HeightScale) : 0.0);
		result = start + delta * s;
	}
	return result;
}

// https://advances.realtimerendering.com/s2006/Tatarchuk-POM.pdf
/// Parallax soft shadow of a mesh toward tangent-space light L, from raw height sh0 at coords
/// (read from the same source as the march).
float GetParallaxSoftShadowMultiplier(float2 coords, float mipLevel, float3 L, float sh0, Texture2D<float4> tex, SamplerState texSampler, uint channel, uint2 pyramid, float quality, float noise, DisplacementParams params, bool applyMeshTV, StochasticOffsets meshOffset)
{
	float shadow = 1.0;
	[branch] if (quality > 0.0 && params.HeightScale > 1e-4)
	{
		const float h0 = AdjustDisplacementNormalized(sh0, params);
		float2 textureDims;
		tex.GetDimensions(textureDims.x, textureDims.y);
		const bool stochastic = MeshParallaxIsStochastic(applyMeshTV);
		const float hMax = MeshParallaxHeightBounds(coords, PyramidLevels - 1, pyramid, stochastic, params, meshOffset).y;
		const ParallaxShadowRay ray = MakeParallaxShadowRay(L, 0.1 * params.HeightScale, h0, hMax, rcp(PyramidTexelsPerUV(textureDims, mipLevel)));
		[branch] if (ray.riseMax > 1e-4)
		{
			uint minLevel = PyramidMinLevel(textureDims, mipLevel);
			// Without bounds no cell is skipped, so cells this fine would use the budget up near the ray's start. Two levels under the
			// start level span the ray in a few.
			[flatten] if (!HasPyramid(pyramid))
				minLevel = max(minLevel, max(PyramidStartLevelOf(ray.uvPerRise * ray.riseMax, minLevel, PyramidBaseCells, PyramidLevels), 2u) - 2u);
			const float visibility = TraceParallaxShadowMesh(coords, h0, ray, minLevel, ParallaxShadowIterations(quality), noise,
				pyramid, stochastic, mipLevel, tex, texSampler, channel, params, applyMeshTV, meshOffset);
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
#	if defined(EM_TERRAIN_BORROWED_LAYERS)
	weights[6] = input.LandBlendWeights2.z;
	weights[7] = input.LandBlendWeights2.w;
#	endif

	const float nearBlendToFar = smoothstep(1024.0 * 1024.0, 2048.0 * 2048.0, distance * distance);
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
