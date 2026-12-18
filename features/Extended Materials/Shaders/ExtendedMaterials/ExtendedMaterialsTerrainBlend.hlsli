// Landscape layer-blend shaping shared by loaded terrain (ExtendedMaterialsTerrain.hlsli) and the LOD land bake
// (TerrainVTLodBake.ps.hlsl), so both draw the same layer borders. Needs Common/Random.hlsli; opens no namespace, as
// ExtendedMaterialsTerrain.hlsli is included inside ExtendedMaterials.

#ifndef EXTENDED_MATERIALS_TERRAIN_BLEND_HLSLI
#define EXTENDED_MATERIALS_TERRAIN_BLEND_HLSLI

// Height-sharpened weight of a layer: pow(w * (1 + HEIGHT_POWER)^(HEIGHT_MULT * h), 1 + HEIGHT_POWER), renormalized.
#define HEIGHT_POWER 2
#define HEIGHT_MULT 8

// Scales each layer's vertex weight by world-space noise (up to 4x either way, renormalized), so height-sharpened
// borders wander organically instead of tracing the linearly interpolated vertex grid in 128-unit stair steps.
void BreakUpTerrainWeights(float2 world, inout float4 w1, inout float2 w2)
{
	float breakup[6];
	[unroll] for (uint n = 0; n < 6; n++)
	{
		const float2 p = world * (1.0 / 96.0) + n * 17.31;
		breakup[n] = exp2(4.0 * (Random::ValueNoise2D(p) * 0.67 + Random::ValueNoise2D(p * 3.7) * 0.33 - 0.5));
	}
	w1 *= float4(breakup[0], breakup[1], breakup[2], breakup[3]);
	w2 *= float2(breakup[4], breakup[5]);
	const float total = dot(w1, 1.0) + w2.x + w2.y;
	if (total > 0.0) {
		w1 /= total;
		w2 /= total;
	}
}

#endif
