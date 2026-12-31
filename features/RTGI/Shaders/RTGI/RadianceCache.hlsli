#ifndef __RTGI_RADIANCE_CACHE_HLSLI__
#define __RTGI_RADIANCE_CACHE_HLSLI__

// Ported from hash_grid_cache.hlsl and gi1.comp of GI-1 in AMD Capsaicin:
//
// Copyright (c) 2025 Advanced Micro Devices, Inc. All rights reserved.
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
//
// The above copyright notice and this permission notice shall be included in
// all copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
// THE SOFTWARE.

#include "Common/Color.hlsli"
#include "Common/ColorManagement.hlsli"
#include "Common/SharedData.hlsli"
#include "RTGI/Common.hlsli"
#include "RTGI/Far.hlsli"

// Light that arrives at the surfaces that rays hit. A hash table maps places to tiles of 2x2 cells, whose size grows with the
// distance from the camera. Rays that hit a surface claim a slot of the table and a tile for it, and read the light of its cell.
// LightCacheCS.hlsl renews the light of the cells that rays hit at a fixed rate: from the lamps and the sun, and from one more
// ray, which reads the cache too. Light therefore bounces on from update to update. Tiles that no ray hits anymore are released.
// The table has to stay sparse for few collisions, so it only holds small slots. The light is in a pool of half as many tiles.
// GI-1 stores the light that surfaces send towards the ray, for shiny materials too. The hits here are matte, so the cells
// hold the light that arrives, by the normal instead of the ray's direction, and all rays that hit a surface share them
namespace RTGI
{
	// Mirrors RTGI.h
	static const uint CACHE_BUCKETS = 16384;
	static const uint CACHE_BUCKET = 16;  // Slots in each
	static const uint CACHE_SLOTS = CACHE_BUCKETS * CACHE_BUCKET;
	static const uint PURGE_TURNS = 8;  // In which all buckets are searched for old tiles
	static const uint CACHE_TILES = 131072;
	static const uint CACHE_SIDE = 2;                         // Cells of a tile per side
	static const uint CACHE_CELLS = CACHE_SIDE * CACHE_SIDE;  // Of the finest level
	static const uint CACHE_LEVELS = 2;                       // Each halves the side. A cell of the next one is the mean of four
	static const uint CACHE_TILE = 5;                         // Cells of all levels
	static const uint MOST_CACHE_UPDATES = 131072;            // Cells per frame

	static const float CELL_SHARE = 0.05;     // Size of a cell over its distance from the camera, at most. Down to half of it
	static const float LEAST_SIZE = 8.96;     // Of a cell: 12.8 cm. These sizes are those of the World Cache in Unreal Engine 5
	static const float CACHE_SAMPLES = 16.0;  // Rays behind bounced light. A cell comes to 7 and leaves it to a coarser level, whose cells add theirs up
	static const float CACHE_CLOCK = 1024.0;  // Mirrors RTGI.h
	static const uint CACHE_COUNT = 0xFF;     // Bits of a cell's state for the number of rays behind its bounced light, in steps of 1 / COUNT_STEPS. 0 until it has been lit. The others hold the time of the last update
	static const float COUNT_STEPS = 8.0;
	static const uint NO_CELL = 0xFFFFFFFF;

	// An entry of the hash table
	struct CacheSlot
	{
		uint key;     // See CachePlace. 0 if the slot is free
		uint use;     // The frame in which a ray last hit its tile
		uint tile;    // 1 more than the number of the tile with its light. 0 if there was none left
		uint listed;  // A bit for each cell that is lit in this frame. UpdateCacheCS.hlsl clears them
	};

	// A cell to light, at the place that a ray has hit
	struct CacheUpdate
	{
		float3 position;
		uint normal;
		uint cell;  // See SlotCell
		uint room;  // In the lower half. Above it, whether the ray is short for the next larger and for the next smaller size of cells, and the time since the last update
	};

	struct CachePlace
	{
		uint bucket;
		uint key;     // Never 0
		uint2 local;  // Cell within the tile
	};

	// Doublings of the size of the cells at a place. As it only doubles, cells keep their place while the camera moves
	float CellLevel(float3 position)
	{
		return max(floor(log2(distance(GridEye, position) * CELL_SHARE / LEAST_SIZE)), 0.0);
	}

	float CellSize(float level)
	{
		return LEAST_SIZE * exp2(level);
	}

	// Rays shorter than a tile have their own, as light on the other side of a wall may share the cell
	bool ShortRay(float range, float level)
	{
		return range < CellSize(level) * float(CACHE_SIDE);
	}

	CachePlace PlaceInCache(float3 position, float3 normal, float level, bool shortRay)
	{
		int3 cell = int3(floor(position / CellSize(level))), tile = cell >> 1;
		uint3 local = uint3(cell & 1);
		// The side that the surface faces most, one of six
		float3 along = abs(normal);
		uint axis = along.x >= max(along.y, along.z) ? 0 : (along.y >= along.z ? 1 : 2);
		uint kind = uint(level) | axis << 8 | (normal[axis] < 0.0 ? 1 << 10 : 0) | (shortRay ? 1 << 11 : 0);
		CachePlace place;
		place.bucket = Hash(kind + Hash(uint(tile.x) + Hash(uint(tile.y) + Hash(uint(tile.z))))) % CACHE_BUCKETS;
		place.key = max(Hash(uint(tile.z) ^ Hash(uint(tile.x) ^ Hash(uint(tile.y) ^ Hash(kind ^ 0x9E3779B9)))), 1);
		place.local = axis == 0 ? local.yz : (axis == 1 ? local.xz : local.xy);
		return place;
	}

	// A cell of the finest level by its slot. Rays that have just claimed the slot do not know its tile yet
	uint SlotCell(uint slot, uint2 local)
	{
		return slot * CACHE_CELLS + local.x + local.y * CACHE_SIDE;
	}

	uint CacheCell(uint tile, uint2 local, uint level)
	{
		static const uint FIRST[CACHE_LEVELS] = { 0, 4 };
		local >>= level;
		return tile * CACHE_TILE + FIRST[level] + local.x + local.y * (CACHE_SIDE >> level);
	}

	// Share of a cell's light that a ray brings to its probe, with 10 bits per channel
	uint PackShare(float3 share)
	{
		uint3 q = uint3(sqrt(saturate(share)) * 1023.0 + 0.5);
		return q.x | q.y << 10 | q.z << 20;
	}

	float3 UnpackShare(uint packed)
	{
		float3 v = float3(uint3(packed, packed >> 10, packed >> 20) & 0x3FF) / 1023.0;
		return v * v;
	}

	// Stands for the light around a surface as long as no ray has gathered it
	float3 UnknownLight(float3 normal)
	{
		return SkylightLeaking * FarAmbient(normal, false);
	}

	// Light of the lamps in a cell, with the directional light that some interiors have for the probes' rays only. It has no shadows, so it
	// just needs the normal. The cell does not contain it: the normals of the surfaces in a cell differ
	float3 AddBouncedSun(float3 direct, float3 normal)
	{
		[branch] if (SunMode == 1)
		{
			float3 sun = Color::BRDFScale * Color::DirectionalLight(SharedData::DirLightColor.xyz) * saturate(dot(normal, normalize(SharedData::DirLightDirection.xyz)));
			direct = ColorManagement::SceneToLinear(ColorManagement::LinearToScene(direct) + sun);
		}
		return direct;
	}

	// Time since the last update of a cell. It does not depend on the length of single frames
	uint CellAge(uint state)
	{
		return (CacheTime - (state >> 8)) & 0xFFFFFF;
	}

#if defined(CACHE_SLOTS_READ)
	StructuredBuffer<CacheSlot> CacheSlots : register(CACHE_SLOTS_READ);

	// Where the light of a cell is stored. NO_CELL if it has no tile
	uint StoredCell(uint slotCell)
	{
		uint slot = slotCell / CACHE_CELLS, local = slotCell % CACHE_CELLS, tile = slotCell == NO_CELL ? 0 : CacheSlots[slot].tile;
		return tile ? CacheCell(tile - 1, uint2(local % CACHE_SIDE, local / CACHE_SIDE), 0) : NO_CELL;
	}

	// The cell of a surface, for one size of the cells. NO_CELL if there is none
	uint FindCellOfLevel(float3 position, float3 normal, float level, bool shortRay)
	{
		CachePlace place = PlaceInCache(position, normal, level, shortRay);
		uint first = place.bucket * CACHE_BUCKET;
		[loop] for (uint i = first; i < first + CACHE_BUCKET; i++)
		{
			if (CacheSlots[i].key == place.key)
				return StoredCell(SlotCell(i, place.local));
		}
		return NO_CELL;
	}

	// The cell of a surface that a ray of this length has hit
	uint FindCacheCell(float3 position, float3 normal, float range)
	{
		float level = CellLevel(position);
		return FindCellOfLevel(position, normal, level, ShortRay(range, level));
	}
#endif

#if defined(CACHE_DIRECT)
#	if !defined(CACHE_BUFFER)
#		define CACHE_BUFFER StructuredBuffer
#	endif
	CACHE_BUFFER<uint> CacheDirect : register(CACHE_DIRECT);      // Light of the lamps and the sun, for the cells of the finest level. See PackRadiance
	CACHE_BUFFER<uint> CacheIndirect : register(CACHE_INDIRECT);  // Bounced light, for all levels
	CACHE_BUFFER<uint> CacheState : register(CACHE_STATE);        // See CACHE_COUNT

	// Light that arrives in a cell from the lamps and the sun, and bounced light. False if it has not been lit yet
	bool ReadCell(uint cell, out float3 direct, out float3 bounced)
	{
		direct = bounced = 0.0;
		uint tile = cell / CACHE_TILE, place = cell % CACHE_TILE;
		if (!(CacheState[cell] & CACHE_COUNT))
			return false;
		direct = UnpackRadiance(CacheDirect[tile * CACHE_CELLS + place]);
		[branch] if (MultiBounce)
		{
			uint2 local = uint2(place % CACHE_SIDE, place / CACHE_SIDE);
			uint level = 0, from = cell;
			[loop] while (level < CACHE_LEVELS - 1 && float(CacheState[from] & CACHE_COUNT) < CACHE_SAMPLES * COUNT_STEPS)
				from = CacheCell(tile, local, ++level);
			// The coarser levels of a new tile follow after its first update
			if (!(CacheState[from] & CACHE_COUNT))
				from = cell;
			bounced = UnpackRadiance(CacheIndirect[from]);
		}
		return true;
	}
#endif
}

#endif  // __RTGI_RADIANCE_CACHE_HLSLI__
