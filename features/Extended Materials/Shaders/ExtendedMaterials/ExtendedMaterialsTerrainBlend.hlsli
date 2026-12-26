// Landscape layer-blend shaping shared by loaded terrain (ExtendedMaterialsTerrain.hlsli) and the LOD land bake
// (TerrainVTLodBake.ps.hlsl), so both draw the same layer borders. The blend must depend on a layer's texture, weight
// and height only, never on its index: neighbouring quads hold the same texture at different indices.

#ifndef EXTENDED_MATERIALS_TERRAIN_BLEND_HLSLI
#define EXTENDED_MATERIALS_TERRAIN_BLEND_HLSLI

// Height-sharpened weight of a layer: pow(w * (1 + HEIGHT_POWER)^(HEIGHT_MULT * h), 1 + HEIGHT_POWER), renormalized.
#define HEIGHT_POWER 2
#define HEIGHT_MULT 8

// Height of a layer without a height map, as the LOD palette stores it (C++: kNeutralHeight). Not exactly 0.5: a
// layer at the zero height of unused layers would skip the sharpening (SharpenTerrainWeights), which LOD land never does.
#define EM_TERRAIN_NEUTRAL_HEIGHT (128.0 / 255.0)

#endif
