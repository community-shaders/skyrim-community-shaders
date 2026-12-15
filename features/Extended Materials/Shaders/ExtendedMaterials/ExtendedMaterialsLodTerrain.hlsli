// LAND layers of the cells around the camera (C++: LodTerrain), bound for terrain virtual texture bakes.
// LodTerrainData (t107), cell slot s = cell mod EM_LOD_TERRAIN_CELLS:
//   [s * 34 + q * 17 + v]: vertex v (row 0 south) of quad q: x layer 0-3 weights, y weights 4-5 | VCLR565 << 16,
//   z elevation (asfloat, world units; below -1e30 without LAND heights)
//   [(s.x * 2 + q.x) * 2 + {0, 1}, EM_LOD_TERRAIN_CELLS * 34 + s.y * 2 + q.y]: palette slices of layers 0-5; cell key

#ifndef EM_LOD_TERRAIN_HLSLI
#define EM_LOD_TERRAIN_HLSLI

#define EM_LOD_TERRAIN_CELLS 32
#define EM_LOD_TERRAIN_CELL_UNITS 4096.0
#define EM_LOD_TERRAIN_QUAD_UNITS 2048.0
#define EM_LOD_TERRAIN_VERTEX_UNITS 128.0

Texture2D<uint4> LodTerrainData : register(t107);

cbuffer LodTerrain : register(b13)
{
	float4 LodTerrainWindow;         // xy: window corner (absolute world units), z: 1 when the window holds data, w: 1 to height-blend
	int4 LodTerrainCell;             // xy: absolute cell of the window corner
	float4 LodBakeRect;              // xy: world min of the tile (border included), zw: world size
	float4 VTBakeRect;               // LodBakeRect with xy minus the camera, for the replayed passes' vertex shader
	float4 LodTerrainEye;            // xyz: the draws' camera offset (FrameBuffer::CameraPosAdjust), for LOD land's vertex shader
	float4 LodTerrainSpecPower[32];  // specular power of palette slice p in [p / 4][p % 4]
};

/// Data texel of vertex `v` (0-16) of absolute quad `quad`, and the quad's layer slices; false when its cell is not loaded.
bool LodTerrainQuad(int2 quad, uint2 v, out int2 vertexTexel, out uint2 slices)
{
	const int2 cell = (int2)floor(quad * 0.5);
	const int2 rel = cell - LodTerrainCell.xy;
	const uint2 slot = (uint2)(cell & (EM_LOD_TERRAIN_CELLS - 1));
	const uint2 q = (uint2)(quad - cell * 2);
	const int2 quadTexel = int2((slot.x * 2 + q.x) * 2, EM_LOD_TERRAIN_CELLS * 34 + slot.y * 2 + q.y);
	vertexTexel = int2(slot * 34 + q * 17 + v);
	slices = LodTerrainData.Load(int3(quadTexel, 0)).xy;
	const uint key = (uint(cell.x) & 0xFFFF) | (uint(cell.y) << 16);
	return LodTerrainWindow.z != 0.0 && all(rel >= 0) && all(rel < EM_LOD_TERRAIN_CELLS) && LodTerrainData.Load(int3(quadTexel + int2(1, 0), 0)).x == key;
}

/// Terrain surface height and geometric normal at absolute `world` from the LAND vertex heights, bilinear over the
/// 128-unit grid; false where the cell is not loaded or has no heights.
/// shortcut: bilinear, where the engine mesh is two triangles per grid square; within a unit or two on steep
/// slopes, so match the triangle split if blends visibly float.
bool LodTerrainElevation(float2 world, out float z, out float3 normal)
{
	z = 0.0;
	normal = float3(0, 0, 1);
	const float2 p = world / EM_LOD_TERRAIN_VERTEX_UNITS;
	const int2 g = (int2)floor(p);
	const float2 f = p - g;
	const int2 quad = (int2)floor(g / 16.0);
	int2 texel;
	uint2 unusedSlices;
	bool found = LodTerrainQuad(quad, uint2(g - quad * 16), texel, unusedSlices);
	[branch] if (found)
	{
		const float h00 = asfloat(LodTerrainData.Load(int3(texel, 0)).z);
		const float h10 = asfloat(LodTerrainData.Load(int3(texel + int2(1, 0), 0)).z);
		const float h01 = asfloat(LodTerrainData.Load(int3(texel + int2(0, 1), 0)).z);
		const float h11 = asfloat(LodTerrainData.Load(int3(texel + int2(1, 1), 0)).z);
		z = lerp(lerp(h00, h10, f.x), lerp(h01, h11, f.x), f.y);
		const float2 slope = float2(lerp(h10 - h00, h11 - h01, f.y), lerp(h01 - h00, h11 - h10, f.x)) / EM_LOD_TERRAIN_VERTEX_UNITS;
		normal = normalize(float3(-slope, 1.0));
		found = min(min(h00, h10), min(h01, h11)) > -1e30;
	}
	return found;
}

#endif  // EM_LOD_TERRAIN_HLSLI
