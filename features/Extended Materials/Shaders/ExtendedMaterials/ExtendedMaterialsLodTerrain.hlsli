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

#if defined(DCLF_BINDLESS) || defined(CS_ORG_BINDLESS)
// Bindless builds read the constants from a buffer of float4 rows (t33), the same bytes as the cbuffer below: Drawcall Limit
// Fix's draws keep b13 for their frame block. Rows, not one structure: a structure this size is over D3D's 2048-byte stride limit.
ORG_HEADER_SRV(StructuredBuffer<float4>, LodTerrainConstants, 33)
#	define LodTerrainWindow LodTerrainConstants[0]
#	define LodTerrainCell asint(LodTerrainConstants[1])
#	if !defined(LodBakeRect)
#		define LodBakeRect LodTerrainConstants[2]
#	endif
#	define VTBakeRect LodTerrainConstants[3]
#	define LodTerrainEye LodTerrainConstants[4]
#	define EM_LOD_TERRAIN_SPEC_POWER_ROW 5
#	define EM_LOD_TERRAIN_PBR_ROW 37
#else
cbuffer LodTerrain : register(b13)
{
	float4 LodTerrainWindow;         // xy: window corner (absolute world units), z: 1 when the window holds data, w: 1 to height-blend
	int4 LodTerrainCell;             // xy: absolute cell of the window corner
	float4 LodBakeRect;              // xy: world min of the tile (border included), zw: world size
	float4 VTBakeRect;               // LodBakeRect with xy minus the camera, for the replayed passes' vertex shader
	float4 LodTerrainEye;            // xyz: the draws' camera offset (FrameBuffer::CameraPosAdjust), for LOD land's vertex shader; w: 1 to snap LOD land
	float4 LodTerrainSpecPower[32];  // specular power of palette slice p in [p / 4][p % 4]
	float4 LodTerrainPbr[128];       // TruePBR palette slice p: RMAOS as loaded TruePBR land scales it (map mean); 0 for a legacy set
};
#endif

/// Specular power of palette slice p.
float LodTerrainSpecPowerOf(uint p)
{
#if defined(DCLF_BINDLESS) || defined(CS_ORG_BINDLESS)
	return LodTerrainConstants[EM_LOD_TERRAIN_SPEC_POWER_ROW + (p >> 2)][p & 3];
#else
	return LodTerrainSpecPower[p >> 2][p & 3];
#endif
}

/// TruePBR RMAOS of palette slice p; 0 for a legacy set.
float4 LodTerrainPbrOf(uint p)
{
#if defined(DCLF_BINDLESS) || defined(CS_ORG_BINDLESS)
	return LodTerrainConstants[EM_LOD_TERRAIN_PBR_ROW + p];
#else
	return LodTerrainPbr[p];
#endif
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

// LOD land within this many cells of the camera snaps fully; the snap fades out over the next EM_LOD_TERRAIN_SNAP_FADE_CELLS.
// The LAND window (C++: LodTerrain, kCells and kRecentreCells) recentres once the camera's cell is more than 4 from its
// centre, so it always holds the cells within 10 of the camera: the snap ends there, and cells streaming in at the
// window's edge never move a vertex.
#define EM_LOD_TERRAIN_SNAP_CELLS 8.0
#define EM_LOD_TERRAIN_SNAP_FADE_CELLS 2.0
// A vertex hanging farther than this below the LAND is a block's skirt, not its surface: above the height error of LOD
// surfaces, below the skirt depth of LOD generators.
// shortcut: skirts shallower than this still flatten; mark skirt vertices in the mesh if a generator makes them.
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
	const float cells = max(abs(world.x), abs(world.y)) / EM_LOD_TERRAIN_CELL_UNITS;
	const float weight = eye.w * saturate((EM_LOD_TERRAIN_SNAP_CELLS + EM_LOD_TERRAIN_SNAP_FADE_CELLS - cells) / EM_LOD_TERRAIN_SNAP_FADE_CELLS);
	float offset = 0.0;
	[branch] if (weight > 0.0)
	{
		float landZ;
		float3 unusedNormal;
		if (LodTerrainElevation(world.xy + eye.xy, landZ, unusedNormal)) {
			const float height = landZ - eye.z - world.z;
			offset = height < EM_LOD_TERRAIN_SKIRT_DEPTH ? height * weight : 0.0;
		}
	}
	return offset;
}

#endif  // EM_LOD_TERRAIN_HLSLI
