#define PROBE_REQUESTS u1
#define PROBE_REQUEST_COUNT u2
#define PROBE_TABLE u3
#include "RTGI/Screen.hlsli"

RWStructuredBuffer<uint> ProbeUseRW : register(u0);  // Frame in which the screen last used a probe

static const uint BLOCK = 8;

groupshared uint GroupCells[BLOCK * BLOCK];  // Table places of the cells that a thread has taken, + 1

namespace RTGI
{
	// Marks the probes that GatherIrradiance reads for a surface as used, and requests those that are missing. Most pixels of a block
	// share their cell, which one of its threads takes care of. If two cells have the same hash, some is done twice
	void MarkSurface(float3 surface, float3 normal, float3 view)
	{
		GridPair grids = FindGrids(surface);
		[loop] for (uint g = 0; g < grids.count; g++)
		{
			GridCell at = CellOf(grids, g, surface, normal, view);
			uint cell = TablePlace(at.corner, at.grid) + 1, before;
			if (at.share <= 0.0)
				continue;
			InterlockedExchange(GroupCells[Hash(cell) % (BLOCK * BLOCK)], cell, before);
			if (before == cell)
				continue;
			[loop] for (uint i = 0; i < 8; i++)
			{
				uint place = TablePlace(at.corner + CellCorner(i), at.grid), entry = ProbeTable[place], probe = entry - TABLE_PROBES;
				if (entry < REQUESTED)
					Request(place);
				else if (probe < POOL)
					ProbeUseRW[probe] = Frame;
			}
		}
	}

	void MarkPixel(uint2 pixel)
	{
		float3 position, normal;
		if (any(pixel >= Dimensions) || !LoadSurface(pixel, position, normal))
			return;
		float3 view = -normalize(position);
		MarkSurface(position + FrameBuffer::CameraPosAdjust.xyz, normal, view);
		// A water surface in front of the pixel is not in the depth buffer yet
		float height = SharedData::GetWaterData(position).w - FrameBuffer::CameraPosAdjust.z;
		if (height < 0.0 && position.z < height)
			MarkSurface(position * (height / position.z) + FrameBuffer::CameraPosAdjust.xyz, float3(0.0, 0.0, 1.0), view);
	}
}

// Finds the probes of all pixels, so that each has its light in the same frame
[numthreads(BLOCK, BLOCK, 1)] void main(uint3 pixel : SV_DispatchThreadID, uint index : SV_GroupIndex) {
	GroupCells[index] = 0;
	GroupMemoryBarrierWithGroupSync();
	RTGI::MarkPixel(pixel.xy);
}
