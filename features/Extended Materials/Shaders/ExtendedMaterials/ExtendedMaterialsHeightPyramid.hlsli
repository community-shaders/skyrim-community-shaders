#ifndef EXTENDED_MATERIALS_HEIGHT_PYRAMID_HLSLI
#define EXTENDED_MATERIALS_HEIGHT_PYRAMID_HLSLI

// Shader-side reads of the height pyramid array: one conservative (min, max) pyramid per
// height texture, built once by ExtendedMaterials::HeightPyramidCache (HeightPyramid.cs.hlsl)
// and shared by every draw that binds the texture. Each draw's slices arrive in
// Permutation::HeightPyramidSlices: mesh source 0 is the parallax / TruePBR displacement map
// and source 1 the complex-material environment mask; landscape sources 0-5 are the six
// layers' height maps. Slice 0 is a full-range (0, 1) pyramid that stands in for any texture
// the cache could not build.

#include "ExtendedMaterials/ExtendedMaterialsHeightPyramidLayout.hlsli"

// Bindless builds (Drawcall Limit Fix's draws, ORG Lighting) carry no draw's slices (Permutation.hlsli), so every draw reads
// slice 0, the full-range pyramid. They use its content as constants and bind no array.
#if defined(DCLF_BINDLESS) || defined(CS_ORG_BINDLESS) || defined(DCLF_DEPTH_ONLY)
#	define EM_HEIGHT_PYRAMID_SLICE0_ONLY
#else
Texture2DArray<float2> TexHeightPyramids : register(t24);
#endif

namespace ExtendedMaterials
{
	static const uint HeightSourceMeshParallax = 0;
	static const uint HeightSourceMeshEnvMask = 1;

	/// Pyramid slice of height source `source` (0-7) for the current draw.
	inline uint HeightPyramidSlice(uint source)
	{
		const uint packed = Permutation::HeightPyramidSlices[source >> 1];
		return (source & 1) ? (packed >> 16) : (packed & 0xFFFF);
	}

	/// Raw-channel (min, max) over the dilated level-`level` cell containing uv (wrapping).
	inline float2 PyramidBounds(uint slice, uint level, float2 uv)
	{
#if defined(EM_HEIGHT_PYRAMID_SLICE0_ONLY)
		// Slice 0's content: every cell holds the full range.
		return float2(0.0, 1.0);
#else
		const uint n = PyramidBaseCells >> level;
		const uint2 cell = min((uint2)(frac(uv) * n), n - 1);
		return TexHeightPyramids.Load(int4(PyramidLevelOrigin(level) + cell, slice, 0));
#endif
	}

	/// PyramidBounds for a Terrain Variation fetch, which blends the texture at uv + offset1
	/// and uv + offset2. The blend is convex, so it lies within the union of both fetches'
	/// ranges. A shifted cell straddles cells of the grid, so the lookup goes one level coarser,
	/// whose one-cell margin covers that misalignment (PyramidMinLevel adds the same level).
	inline float2 PyramidBoundsStochastic(uint slice, uint level, float2 uv, StochasticOffsets offsets)
	{
		const uint coarse = min(level + 1, PyramidLevels - 1);
		const float2 a = PyramidBounds(slice, coarse, uv + offsets.offset1);
		const float2 b = PyramidBounds(slice, coarse, uv + offsets.offset2);
		return float2(min(a.x, b.x), max(a.y, b.y));
	}

	/// floor(log2) of the slice's source width and height.
	inline float2 PyramidSourceLog2Dims(uint slice)
	{
#if defined(EM_HEIGHT_PYRAMID_SLICE0_ONLY)
		// Slice 0's info texel: a source of one texel per base cell, as PyramidBounds above.
		const float log2Cells = (float)firstbithigh(PyramidBaseCells);
		return float2(log2Cells, log2Cells);
#else
		return round(TexHeightPyramids.Load(int4(PyramidInfoTexel, slice, 0)) * 255.0);
#endif
	}

	/// Finest level whose bounds hold every sample a fetch at `mip` can return inside a cell.
	/// A bilinear sample at mip m reads top-mip texels up to 1.5 * 2^m texels away, and a level
	/// L cell's stored range covers one cell (2^L * source / 128 texels) beyond it.
	/// Stochastic fetches look up one level coarser (PyramidBoundsStochastic).
	inline uint PyramidMinLevel(uint slice, float mip)
	{
		const float2 log2Dims = PyramidSourceLog2Dims(slice);
		const float log2TexelsPerCell = min(log2Dims.x, log2Dims.y) - log2((float)PyramidBaseCells);
		const float level = ceil(0.585 + max(mip, 0.0) - log2TexelsPerCell);  // log2(1.5) = 0.585
		return (uint)clamp(level, 0.0, (float)(PyramidLevels - 1));
	}

	/// Source texels per UV unit at `mip`, along the slice's larger axis.
	inline float PyramidTexelsPerUV(uint slice, float mip)
	{
		const float2 log2Dims = PyramidSourceLog2Dims(slice);
		return exp2(max(log2Dims.x, log2Dims.y) - max(mip, 0.0));
	}

	/// Coarsest level a trace over `levels` bounds levels of `baseCells` level-0 cells per UV
	/// needs: the one where the whole ray spans about one cell.
	inline uint PyramidStartLevelOf(float2 rayUV, uint minLevel, uint baseCells, uint levels)
	{
		const float cells = max(abs(rayUV.x), abs(rayUV.y)) * baseCells;
		return (uint)clamp(ceil(log2(max(cells, 1.0))), (float)minLevel, (float)(levels - 1));
	}

	// ---- Soft shadow ray ----
	// A ray from the shaded height toward the light through the height field, after
	// Tatarchuk 2006 (horizon test), with a cone-traced penumbra (cf. Quilez's SDF soft
	// shadows). Heights are the march's normalized units; the ray rises one unit per unit of
	// `t`. A point occludes only where the height field is above the ray, so a cavity is
	// shadowed on the side away from the light, not wherever its rim is higher than its floor.

	// Penumbra cone: half-shadow width per unit of ray rise. Sharp at contact, softer with
	// distance from the occluder.
	static const float ParallaxShadowPenumbra = 0.35;
	// Cap on the footprint widening, in normalized height. The footprint grows with the mip, so a high cap would
	// soften distant shadows to nothing.
	static const float ParallaxShadowMaxFootprint = 0.1;

	struct ParallaxShadowRay
	{
		float2 uvPerRise;  // UV offset per unit of ray rise
		float riseMax;     // rise from the origin to the height field's global maximum
		float footprint;   // ray rise across one height texel at the sampled mip
	};

	/// Shadow ray toward tangent-space light L from height h0. uvPerHeight is the march's UV
	/// offset per normalized height unit (its maxHeight); hMax the height field's maximum.
	inline ParallaxShadowRay MakeParallaxShadowRay(float3 L, float uvPerHeight, float h0, float hMax, float texelUV)
	{
		ParallaxShadowRay ray;
		// Same slope compression as the POM view ray, so the shadowed height field is the
		// displaced one, and grazing light stays bounded.
		ray.uvPerRise = L.xy * rcp(saturate(L.z) * 0.7 + 0.3) * uvPerHeight;
		ray.riseMax = max(hMax - h0, 0.0);
		// A texel's height is known only as an average over the texel, so an occluder edge is
		// placed to within one texel. Mapped to ray rise that widens the penumbra: distant
		// surfaces get soft, stable shadows instead of hard blobs of averaged height.
		ray.footprint = min(texelUV * rcp(max(length(ray.uvPerRise), 1e-6)), ParallaxShadowMaxFootprint);
		return ray;
	}

	/// Fraction of the light cone that clears height h sampled at rise t above h0.
	inline float ParallaxShadowTapVisibility(ParallaxShadowRay ray, float h0, float t, float h)
	{
		const float clearance = h0 + t - h;
		return saturate((clearance + ray.footprint) * rcp(t * ParallaxShadowPenumbra + ray.footprint + 1e-5));
	}

	inline float ParallaxShadowFinish(float visibility)
	{
		return visibility * visibility * (3.0 - 2.0 * visibility);
	}

	/// Distance along a ray from `uv` (in cells of level `n` per UV) to the cell boundary, per
	/// unit of ray parameter, for a ray moving `cellsPerParam` cells per unit.
	inline float PyramidCellExit(float2 uv, float n, float2 cellsPerParam)
	{
		const float2 p = frac(uv) * n;
		const float2 cell = floor(p);
		const float2 dist = float2(cellsPerParam.x > 0.0 ? cell.x + 1.0 - p.x : p.x - cell.x,
			cellsPerParam.y > 0.0 ? cell.y + 1.0 - p.y : p.y - cell.y);
		// An axis the ray does not move along never exits: on a boundary its dist is 0 and would stall the trace.
		const float2 param = abs(cellsPerParam) > 1e-7 ? dist * rcp(abs(cellsPerParam)) : 1e30;
		return min(param.x, param.y);
	}

	/// Ray-parameter step past a cell boundary: 1% of a cell.
	inline float PyramidCellNudge(float2 cellsPerParam)
	{
		return 0.01 * rcp(max(max(abs(cellsPerParam.x), abs(cellsPerParam.y)), 0.01));
	}
}

#endif  // EXTENDED_MATERIALS_HEIGHT_PYRAMID_HLSLI
