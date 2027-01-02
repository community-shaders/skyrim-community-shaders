// LAND layers of the cells around the camera (C++: LodTerrain), bound for terrain virtual texture bakes.
// LodTerrainData (t27), cell slot s = cell mod EM_LOD_TERRAIN_CELLS:
//   [s * 34 + q * 17 + v]: vertex v (row 0 south) of quad q: x layer 0-3 weights, y weights 4-5 | VCLR565 << 16,
//   z elevation (asfloat, world units; below -1e30 without LAND heights)
//   [(s.x * 2 + q.x) * 2 + {0, 1}, EM_LOD_TERRAIN_CELLS * 34 + s.y * 2 + q.y]: palette slices of layers 0-5; cell key

#ifndef EM_LOD_TERRAIN_HLSLI
#define EM_LOD_TERRAIN_HLSLI

#define EM_LOD_TERRAIN_CELLS 32
#define EM_LOD_TERRAIN_CELL_UNITS 4096.0
#define EM_LOD_TERRAIN_QUAD_UNITS 2048.0
#define EM_LOD_TERRAIN_VERTEX_UNITS 128.0

#include "Common/OrgResources.hlsli"

ORG_HEADER_SRV(Texture2D<uint4>, LodTerrainData, 27)

// The constants are a buffer of float4 rows (t33): Drawcall Limit Fix's draws keep b13 for their frame block. Rows, not
// one structure: a structure this size is over D3D's 2048-byte stride limit.
ORG_HEADER_SRV(StructuredBuffer<float4>, LodTerrainConstants, 33)
#define LodTerrainWindow LodTerrainConstants[0]
#define LodTerrainCell asint(LodTerrainConstants[1])
#define EM_LOD_TERRAIN_SPEC_POWER_ROW 2
#define EM_LOD_TERRAIN_PBR_ROW 34
// A row for each cell slot y; 4 bits for each slot x, bit q set where the game hides quad q of a loaded cell.
#define EM_LOD_TERRAIN_HIDDEN_ROW 162

/// Specular power of palette slice p.
float LodTerrainSpecPowerOf(uint p)
{
	return LodTerrainConstants[EM_LOD_TERRAIN_SPEC_POWER_ROW + (p >> 2)][p & 3];
}

/// TruePBR RMAOS of palette slice p; 0 for a legacy set.
float4 LodTerrainPbrOf(uint p)
{
	return LodTerrainConstants[EM_LOD_TERRAIN_PBR_ROW + p];
}

/// True where the game hides the loaded land at absolute `world`: a mesh such as a road stands in for it, often below the
/// LAND heights.
bool LodTerrainHidden(float2 world)
{
	const int2 quad = (int2)floor(world / EM_LOD_TERRAIN_QUAD_UNITS);
	const uint2 slot = (uint2)((quad >> 1) & (EM_LOD_TERRAIN_CELLS - 1));
	const uint2 q = (uint2)(quad & 1);
	const uint4 hiddenQuads = asuint(LodTerrainConstants[EM_LOD_TERRAIN_HIDDEN_ROW + slot.y]);
	return ((hiddenQuads[slot.x >> 3] >> ((slot.x & 7) * 4 + q.y * 2 + q.x)) & 1) != 0;
}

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
/// Bilinear, where the engine mesh is two triangles per grid square: within a unit or two on steep slopes.
bool LodTerrainElevation(float2 world, out float z, out float3 normal)
{
	z = 0.0;
	normal = float3(0, 0, 1);
	// The height moves LOD land's vertices, which the depth and the colour vertex modules must place the same, to the bit.
	precise float2 p = world / EM_LOD_TERRAIN_VERTEX_UNITS;
	const int2 g = (int2)floor(p);
	precise float2 f = p - g;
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
		// Written out, as `precise` has no effect on lerp in SPIR-V.
		precise float south = h00 + (h10 - h00) * f.x;
		precise float north = h01 + (h11 - h01) * f.x;
		precise float height = south + (north - south) * f.y;
		z = height;
		const float2 slope = float2(lerp(h10 - h00, h11 - h01, f.y), lerp(h01 - h00, h11 - h10, f.x)) / EM_LOD_TERRAIN_VERTEX_UNITS;
		normal = normalize(float3(-slope, 1.0));
		found = min(min(h00, h10), min(h01, h11)) > -1e30;
	}
	return found;
}

/// Brightness of the LAND's vertex colour at absolute `world`: its largest channel, which the page albedo leaves out. 1 where the
/// cell is not loaded.
float LodTerrainVertexBrightness(float2 world)
{
	const float2 p = world / EM_LOD_TERRAIN_VERTEX_UNITS;
	const int2 g = (int2)floor(p);
	const float2 f = p - g;
	const int2 quad = (int2)floor(g / 16.0);
	int2 texel;
	uint2 unusedSlices;
	float3 color = 1.0;
	[branch] if (LodTerrainQuad(quad, uint2(g - quad * 16), texel, unusedSlices))
	{
		color = 0.0;
		[unroll] for (uint i = 0; i < 4; i++)
		{
			const int2 corner = int2(i & 1, i >> 1);
			const uint c = LodTerrainData.Load(int3(texel + corner, 0)).y >> 16;
			const float2 weight = lerp(1.0 - f, f, corner);
			color += weight.x * weight.y * float3((c >> 11) / 31.0, ((c >> 5) & 63) / 63.0, (c & 31) / 31.0);
		}
	}
	return max(max(color.r, color.g), color.b);
}

// LOD land within this many cells of the camera snaps fully; the snap fades out over the next EM_LOD_TERRAIN_SNAP_FADE_CELLS.
// The LAND window (C++: LodTerrain, kCells and kRecentreCells) recentres once the camera's cell is more than 4 from its
// centre, so it always holds the cells within 10 of the camera: the snap ends there, and cells streaming in at the
// window's edge never move a vertex.
#define EM_LOD_TERRAIN_SNAP_CELLS 8.0
#define EM_LOD_TERRAIN_SNAP_FADE_CELLS 2.0
// A vertex hanging farther than this below the LAND is a block's skirt, not its surface: above the height error of LOD
// surfaces, below the skirt depth of LOD generators.
// Skirts shallower than this still flatten.
#define EM_LOD_TERRAIN_SKIRT_DEPTH 128.0

/// World-space z offset that moves LOD land vertex `world` (camera-relative) onto the LAND surface, so the LOD edge
/// meets the loaded land. The weight follows the vertex's distance from the camera, which changes smoothly as the camera
/// moves: tied to the loaded cells instead, the fade band jumped a whole cell whenever the player crossed a cell border
/// and the LOD land in it bounced between its own heights and the LAND's.
/// Skirts keep their depth: they cover the gaps between neighbouring blocks' simplified edges, and pulled up to the LAND
/// they open those gaps as the camera comes near.
/// @param eye xyz: what `world` is relative to, w: 1 to snap, 0 to leave the vertex.
float LodTerrainSnap(float3 world, float4 eye)
{
	precise float cells = max(abs(world.x), abs(world.y)) / EM_LOD_TERRAIN_CELL_UNITS;
	precise float weight = eye.w * saturate((EM_LOD_TERRAIN_SNAP_CELLS + EM_LOD_TERRAIN_SNAP_FADE_CELLS - cells) / EM_LOD_TERRAIN_SNAP_FADE_CELLS);
	precise float offset = 0.0;
	[branch] if (weight > 0.0)
	{
		float landZ;
		float3 unusedNormal;
		precise float2 absolute = world.xy + eye.xy;
		if (LodTerrainElevation(absolute, landZ, unusedNormal)) {
			precise float height = landZ - eye.z - world.z;
			offset = height < EM_LOD_TERRAIN_SKIRT_DEPTH ? height * weight : 0.0;
		}
	}
	return offset;
}

#endif  // EM_LOD_TERRAIN_HLSLI
