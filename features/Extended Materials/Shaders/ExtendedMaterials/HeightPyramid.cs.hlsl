// Builds the height pyramids of up to 8 textures a run (C++: EnginePorts/Textures/HeightBounds.cpp).
//
// Each cell stores a conservative (min, max) of one channel of a height texture over the cell grown by one cell on every side.
// Bilinear samples at any mip are blends of top-mip texels near the sample point, so any height the parallax trace or shadow
// reads inside a cell lies in its stored range once the caller picks a level whose one-cell margin covers the sample
// footprint (PyramidMinLevel).
//
// Three dispatches with full barriers between them. The group's z is the build.
// BuildFine:   exact bounds of the finest cells, over the source texels whose bilinear footprint reaches the cell, and the
//              next three levels from them.                                                     Source -> Scratch
// BuildCoarse: exact bounds of the last four levels.                                            Scratch -> Scratch
// Dilate:      every cell's bounds joined with its 8 neighbours' (wrapping), rounded outward to 8 bits.  Scratch -> Target

#include "Common/OrgResources.hlsli"

#include "Common/DeviceRef.hlsli"
#include "ExtendedMaterials/ExtendedMaterialsHeightPyramidLayout.hlsli"

// Mirrors HeightBounds.cpp's Build. The latch holds one per build.
struct HeightPyramidBuild
{
	uint Source;   // the height texture's heap slot
	uint Channel;  // the channel that holds height
	uint2 Target;  // a DeviceRef, the pyramid's place
};

// In HeightBounds.cpp's PushBlock order.
#define HEIGHT_PYRAMID_RESOURCES(X)              \
	X(UAV, RWStructuredBuffer<uint>, Scratch, 0) \
	X(LATCH, HeightPyramidBuild, FirstBuild, 1)
ORG_PUSH_BLOCK(HEIGHT_PYRAMID_RESOURCES(ORG_HANDLE))
HEIGHT_PYRAMID_RESOURCES(ORG_RESOURCE)

HeightPyramidBuild ReadBuild(uint a_build)
{
	ByteAddressBuffer builds = ResourceDescriptorHeap[OrgHandle_FirstBuild];
	return builds.Load<HeightPyramidBuild>(OrgOffset_FirstBuild + a_build * 16);
}

// Scratch bounds are 16 bits each: the min in the low half.
uint PackBounds(float lo, float hi)
{
	return (uint)floor(saturate(lo) * 65535.0) | ((uint)ceil(saturate(hi) * 65535.0) << 16);
}

uint JoinBounds(uint a, uint b)
{
	return min(a & 0xFFFF, b & 0xFFFF) | (max(a >> 16, b >> 16) << 16);
}

uint ScratchIndex(uint a_build, uint a_level, uint2 a_cell)
{
	return a_build * ExtendedMaterials::PyramidCells + ExtendedMaterials::PyramidCellIndex(a_level, a_cell);
}

groupshared uint GroupBounds[256];

// One halving inside the group: each corner thread of a 2^a_step block joins the four corners of the last step's blocks. No thread
// reads an entry another one writes in the same step.
void Halve(uint2 a_local, uint2 a_id, uint a_side, uint a_step, uint a_firstLevel, uint a_build)
{
	const uint size = 1u << a_step;
	if (all((a_local & (size - 1)) == 0)) {
		const uint reach = size >> 1;
		const uint at = a_local.y * a_side + a_local.x;
		const uint joined = JoinBounds(JoinBounds(GroupBounds[at], GroupBounds[at + reach]),
			JoinBounds(GroupBounds[at + reach * a_side], GroupBounds[at + reach * a_side + reach]));
		GroupBounds[at] = joined;
		Scratch[ScratchIndex(a_build, a_firstLevel + a_step, a_id >> a_step)] = joined;
	}
}

[numthreads(8, 8, 1)] void BuildFine(uint3 id : SV_DispatchThreadID, uint3 local : SV_GroupThreadID, uint index : SV_GroupIndex) {
	const HeightPyramidBuild build = ReadBuild(id.z);
	Texture2D<float4> source = ResourceDescriptorHeap[NonUniformResourceIndex(build.Source)];
	uint2 dims;
	source.GetDimensions(dims.x, dims.y);
	const float2 texelsPerCell = float2(dims) / ExtendedMaterials::PyramidBaseCells;

	// A bilinear sample inside the cell reads texels floor(x - 0.5) and floor(x - 0.5) + 1, x = uv * dims, so these texels bound
	// every top-mip sample in the cell.
	const int2 first = int2(floor(id.xy * texelsPerCell)) - 1;
	const int2 last = int2(ceil((id.xy + 1) * texelsPerCell));

	float lo = 1.0;
	float hi = 0.0;
	[loop] for (int y = first.y; y <= last.y; y++)
	{
		// first is at least -1. A small texture's cell can also reach one texel past the far edge.
		const uint wy = uint(y + (int)dims.y) % dims.y;
		[loop] for (int x = first.x; x <= last.x; x++)
		{
			const uint wx = uint(x + (int)dims.x) % dims.x;
			const float h = source.Load(int3(wx, wy, 0))[build.Channel];
			lo = min(lo, h);
			hi = max(hi, h);
		}
	}
	const uint packed = PackBounds(lo, hi);
	GroupBounds[index] = packed;
	Scratch[ScratchIndex(id.z, 0, id.xy)] = packed;

	[unroll] for (uint halving = 1; halving <= 3; halving++)
	{
		GroupMemoryBarrierWithGroupSync();
		Halve(local.xy, id.xy, 8, halving, 0, id.z);
	}
}

	// Level 3 is 16x16 cells: one group a build.
	[numthreads(16, 16, 1)] void BuildCoarse(uint3 id : SV_DispatchThreadID, uint index : SV_GroupIndex)
{
	GroupBounds[index] = Scratch[ScratchIndex(id.z, 3, id.xy)];
	[unroll] for (uint halving = 1; halving <= 4; halving++)
	{
		GroupMemoryBarrierWithGroupSync();
		Halve(id.xy, id.xy, 16, halving, 3, id.z);
	}
}

// A cell's bounds as they are stored: the min in the low byte, the max in the high one.
uint DilatedCell(uint a_build, uint a_index)
{
	uint level = 0;
	[loop] while (level + 1 < ExtendedMaterials::PyramidLevels && a_index >= ExtendedMaterials::PyramidLevelFirstCell(level + 1))
		level++;
	const uint n = ExtendedMaterials::PyramidBaseCells >> level;
	const uint inLevel = a_index - ExtendedMaterials::PyramidLevelFirstCell(level);
	const uint2 cell = uint2(inLevel & (n - 1), inLevel / n);

	uint joined = 0x0000FFFF;  // min 1, max 0
	[unroll] for (uint dy = 0; dy < 3; dy++)
	{
		[unroll] for (uint dx = 0; dx < 3; dx++)
		{
			// One cell before, the cell, one after. n is a power of two, so the mask wraps.
			const uint2 neighbour = (cell + uint2(dx, dy) + n - 1) & (n - 1);
			joined = JoinBounds(joined, Scratch[ScratchIndex(a_build, level, neighbour)]);
		}
	}
	// 65535 = 255 * 257. Outward, so the 8 bits stay conservative.
	return ((joined & 0xFFFF) / 257) | ((((joined >> 16) + 256) / 257) << 8);
}

[numthreads(64, 1, 1)] void Dilate(uint3 id : SV_DispatchThreadID) {
	const uint firstCell = id.x * 2;
	if (firstCell >= ExtendedMaterials::PyramidCells)
		return;
	uint word = DilatedCell(id.y, firstCell);
	if (firstCell + 1 < ExtendedMaterials::PyramidCells)
		word |= DilatedCell(id.y, firstCell + 1) << 16;
	DeviceStore(uint, DeviceRefAdd(ReadBuild(id.y).Target, id.x * 4), word);
}
