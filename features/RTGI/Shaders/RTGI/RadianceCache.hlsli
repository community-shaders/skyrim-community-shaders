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

#include "RTGI/Common.hlsli"
#include "RTGI/Far.hlsli"

// Light that arrives at the surfaces that rays hit. A hash table maps places to tiles of 8x8 cells, whose size grows with the
// distance from the camera. Rays that hit a surface claim its tile and read the light of its cell. LightCacheCS.hlsl renews the
// light of the cells that rays hit at a fixed rate: from the lamps and the sun, and from one more ray, which reads the cache
// too. Light therefore bounces on from update to update. Tiles that no ray hits anymore are released.
// GI-1 stores the light that surfaces send towards the ray, for shiny materials too. The hits here are matte, so the cells
// hold the light that arrives, by the normal instead of the ray's direction, and all rays that hit a surface share them
namespace RTGI
{
	// Mirrors RTGI.h
	static const uint CACHE_BUCKETS = 8192;
	static const uint CACHE_BUCKET = 16;  // Tiles in each
	static const uint CACHE_TILES = CACHE_BUCKETS * CACHE_BUCKET;
	static const uint CACHE_SIDE = 8;                         // Cells of a tile per side
	static const uint CACHE_CELLS = CACHE_SIDE * CACHE_SIDE;  // Of the finest level
	static const uint CACHE_LEVELS = 4;                       // Each halves the side. A cell of the next one is the mean of four
	static const uint CACHE_TILE = 85;                        // Cells of all levels
	static const uint MOST_CACHE_UPDATES = 131072;            // Cells per frame
	static const uint MOST_CACHE_TILES = 65535;               // Per frame for UpdateCacheCS.hlsl: the most groups of a dispatch

	static const float CELL_SHARE = 0.04;     // Size of a cell over its distance from the camera
	static const float LEAST_SIZE = 2.0;      // Exponent of the smallest cells: 4 units, 6 cm
	static const float CACHE_SAMPLES = 16.0;  // Rays behind bounced light. A cell comes to 7 and leaves it to a coarser level, whose cells add theirs up
	static const float CACHE_CLOCK = 1024.0;  // Mirrors RTGI.h
	static const uint CACHE_COUNT = 0xFF;     // Bits of a cell's state for the number of rays behind its bounced light, in steps of 1 / COUNT_STEPS. 0 until it has been lit. The others hold the time of the last update
	static const float COUNT_STEPS = 8.0;
	static const uint NO_CELL = 0xFFFFFFFF;

	// A cell to light, at the place that a ray has hit
	struct CacheUpdate
	{
		float3 position;
		uint normal;
		uint cell;
		uint room;  // In the lower half. Above it, whether the ray is short for the next larger and for the next smaller size of cells, and the time since the last update
	};

	struct CachePlace
	{
		uint bucket;
		uint key;     // Never 0
		uint2 local;  // Cell within the tile
	};

	// Exponent of the size of the cells at a place. The sizes are powers of two, so that cells keep their place while the camera moves
	float CellLevel(float3 position)
	{
		return max(floor(log2(distance(GridEye, position) * CELL_SHARE)), LEAST_SIZE);
	}

	// Rays shorter than a tile have their own, as light on the other side of a wall may share the cell
	bool ShortRay(float range, float level)
	{
		return range < exp2(level) * float(CACHE_SIDE);
	}

	CachePlace PlaceInCache(float3 position, float3 normal, float level, bool shortRay)
	{
		int3 cell = int3(floor(position / exp2(level))), tile = cell >> 3, local = cell & 7;
		// Large tiles are less deep than wide along the normal, or they would often hold a floor and the roof above it
		float3 along = abs(normal);
		uint axis = along.x >= max(along.y, along.z) ? 0 : (along.y >= along.z ? 1 : 2);
		static const float DEEP = 7.0;  // Exponent of the depth: 128 units, 1.8 m
		uint shift = uint(clamp(DEEP - level, 1.0, 3.0));
		tile = int3(axis == 0 ? cell.x >> shift : tile.x, axis == 1 ? cell.y >> shift : tile.y, axis == 2 ? cell.z >> shift : tile.z);
		// Three steps per axis. With finer ones, the leaves and rocks of a village fill the table
		uint3 facing = uint3(floor(0.5 + (0.5 * normal + 0.5) * 2.0));
		uint kind = uint(level) | facing.x << 8 | facing.y << 12 | facing.z << 16 | (shortRay ? 1 << 20 : 0) | axis << 21;
		CachePlace place;
		place.bucket = Hash(kind + Hash(uint(tile.x) + Hash(uint(tile.y) + Hash(uint(tile.z))))) % CACHE_BUCKETS;
		place.key = max(Hash(uint(tile.z) ^ Hash(uint(tile.x) ^ Hash(uint(tile.y) ^ Hash(kind ^ 0x9E3779B9)))), 1);
		place.local = uint2(axis == 0 ? local.yz : (axis == 1 ? local.xz : local.xy));
		return place;
	}

	uint CacheCell(uint tile, uint2 local, uint level)
	{
		static const uint FIRST[CACHE_LEVELS] = { 0, 64, 80, 84 };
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

	// Time since the last update of a cell. It does not depend on the length of single frames
	uint CellAge(uint state)
	{
		return (CacheTime - (state >> 8)) & 0xFFFFFF;
	}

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

#	if defined(CACHE_KEYS_READ)
	StructuredBuffer<uint> CacheKeys : register(CACHE_KEYS_READ);

	// The cell of a surface, for one size of the cells. NO_CELL if there is none
	uint FindCellOfLevel(float3 position, float3 normal, float level, bool shortRay)
	{
		CachePlace place = PlaceInCache(position, normal, level, shortRay);
		uint first = place.bucket * CACHE_BUCKET;
		[loop] for (uint i = first; i < first + CACHE_BUCKET; i++)
		{
			if (CacheKeys[i] == place.key)
				return CacheCell(i, place.local, 0);
		}
		return NO_CELL;
	}

	// The cell of a surface that a ray of this length has hit
	uint FindCacheCell(float3 position, float3 normal, float range)
	{
		float level = CellLevel(position);
		return FindCellOfLevel(position, normal, level, ShortRay(range, level));
	}
#	endif
#endif
}

#endif  // __RTGI_RADIANCE_CACHE_HLSLI__
