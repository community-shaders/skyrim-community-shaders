#ifndef EXTENDED_MATERIALS_HEIGHT_PYRAMID_HLSLI
#define EXTENDED_MATERIALS_HEIGHT_PYRAMID_HLSLI

// The height bounds a mesh's view and shadow traces step through (ExtendedMaterialsHeightTrace.hlsli): a pyramid of conservative
// (min, max) cells per height texture, built once when the texture is ready (HeightPyramid.cs.hlsl) and shared by every draw that
// reads the texture. A draw finds it through EM_MESH_HEIGHT_BOUNDS, a buffer view ref (Common/DeviceRef.hlsli) that the includer
// defines. A null ref is the stand-in for a texture without a pyramid, or whose pyramid is not built yet: every cell has the bounds
// (0, 1), so a trace knows no more than the full range.

#include "ExtendedMaterials/ExtendedMaterialsHeightPyramidLayout.hlsli"

#if !defined(EM_MESH_HEIGHT_BOUNDS)
#	define EM_MESH_HEIGHT_BOUNDS uint2(0, 0)
#endif

namespace ExtendedMaterials
{
	inline bool HasPyramid(uint2 pyramid)
	{
		return pyramid.x != 0;
	}

	/// Raw-channel (min, max) over the dilated level-`level` cell containing uv (wrapping).
	inline float2 PyramidBounds(uint2 pyramid, uint level, float2 uv)
	{
		float2 bounds = float2(0.0, 1.0);
#if defined(DCLF_BINDLESS)
		[branch] if (HasPyramid(pyramid))
		{
			const uint n = PyramidBaseCells >> level;
			const uint2 cell = min((uint2)(frac(uv) * n), n - 1);
			const uint index = PyramidCellIndex(level, cell);
			// The pyramids lie in several buffers, so the draws of a wave can differ in it.
#	if defined(DCLF_KEYED_DRAWS)
			ByteAddressBuffer cells = DeviceRefBuffer(pyramid);
#	else
			ByteAddressBuffer cells = ResourceDescriptorHeap[NonUniformResourceIndex(pyramid.x)];
#	endif
			const uint packed = cells.Load(pyramid.y + (index >> 1) * 4) >> ((index & 1) * 16);
			bounds = float2(packed & 0xFF, (packed >> 8) & 0xFF) * (1.0 / 255.0);
		}
#endif
		return bounds;
	}

	/// PyramidBounds for a Terrain Variation fetch, which blends the texture at uv + offset1
	/// and uv + offset2. The blend is convex, so it lies within the union of both fetches'
	/// ranges. A shifted cell straddles cells of the grid, so the lookup goes one level coarser,
	/// whose one-cell margin covers that misalignment (PyramidMinLevel adds the same level).
	inline float2 PyramidBoundsStochastic(uint2 pyramid, uint level, float2 uv, StochasticOffsets offsets)
	{
		const uint coarse = min(level + 1, PyramidLevels - 1);
		const float2 a = PyramidBounds(pyramid, coarse, uv + offsets.offset1);
		const float2 b = PyramidBounds(pyramid, coarse, uv + offsets.offset2);
		return float2(min(a.x, b.x), max(a.y, b.y));
	}

	/// Finest level whose bounds hold every sample a fetch at `mip` of a texture of textureDims can return inside a cell.
	/// A bilinear sample at mip m reads top-mip texels up to 1.5 * 2^m texels away, and a level
	/// L cell's stored range covers one cell (2^L * source / 128 texels) beyond it.
	/// Stochastic fetches look up one level coarser (PyramidBoundsStochastic).
	inline uint PyramidMinLevel(float2 textureDims, float mip)
	{
		const float log2TexelsPerCell = log2(min(textureDims.x, textureDims.y) * rcp((float)PyramidBaseCells));
		const float level = ceil(0.585 + max(mip, 0.0) - log2TexelsPerCell);  // log2(1.5) = 0.585
		return (uint)clamp(level, 0.0, (float)(PyramidLevels - 1));
	}

	/// Texels per UV unit at `mip` of a texture of textureDims, along its larger axis.
	inline float PyramidTexelsPerUV(float2 textureDims, float mip)
	{
		return max(textureDims.x, textureDims.y) * exp2(-max(mip, 0.0));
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
		float texelUV;     // that texel's size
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
		ray.texelUV = texelUV;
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
