// Landscape layer-blend shaping shared by loaded terrain (ExtendedMaterialsTerrain.hlsli) and the LOD land bake
// (TerrainVTLodBake.ps.hlsl), so both draw the same layer borders. The blend must depend on a layer's texture, weight
// and height only, never on its index: neighbouring quads hold the same texture at different indices.

#ifndef EXTENDED_MATERIALS_TERRAIN_BLEND_HLSLI
#define EXTENDED_MATERIALS_TERRAIN_BLEND_HLSLI

// Height-sharpened weight of a layer: pow(w * (1 + HEIGHT_POWER)^(HEIGHT_MULT * h), 1 + HEIGHT_POWER), renormalized.
#define HEIGHT_POWER 2
#define HEIGHT_MULT 8

#endif
