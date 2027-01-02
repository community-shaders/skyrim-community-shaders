// The diagnostic capture's reduced picture of what a pass wrote: one mip and slice of a texture on a grid of at most 480 by 270 cells.
// Every texel is read, so a single NaN shows in the counts. org::capture::ReduceProgram describes the output.
// INTEGER: for an integer format, whose values are not averaged.
// VOLUME: one mip of a volume. A cell covers its texels through the whole depth.

#include "Common/OrgResources.hlsli"

#if defined(INTEGER)
#	define TEXEL uint4
#else
#	define TEXEL float4
#endif

#if defined(VOLUME)
#	define SOURCE Texture3D<TEXEL>
#else
#	define SOURCE Texture2DArray<TEXEL>
#endif

#define CONTENTS_REDUCE_RESOURCES(X)            \
	X(SRV, SOURCE, Source, 0)                   \
	X(UAV, RWStructuredBuffer<uint>, Texels, 0) \
	X(PUSH, uint, GridWidth, 0)                 \
	X(PUSH, uint, GridHeight, 0)
ORG_PUSH_BLOCK(CONTENTS_REDUCE_RESOURCES(ORG_HANDLE))
CONTENTS_REDUCE_RESOURCES(ORG_RESOURCE)

static const uint kGroup = 8;
static const uint kGroupWords = 12;

groupshared TEXEL CellLeast[kGroup * kGroup];
groupshared TEXEL CellMost[kGroup * kGroup];
groupshared uint3 CellCounts[kGroup * kGroup];  // NaN, infinite, all

[numthreads(kGroup, kGroup, 1)] void main(uint2 id : SV_DispatchThreadID, uint2 group : SV_GroupID, uint index : SV_GroupIndex) {
	const uint2 grid = uint2(GridWidth, GridHeight);
	const uint2 groups = (grid + kGroup - 1) / kGroup;
#if defined(INTEGER)
	TEXEL least = 0xFFFFFFFF, most = 0;
#else
	// A cell without a finite texel keeps these.
	TEXEL least = asfloat(0x7F800000), most = asfloat(0xFF800000);
#endif
	uint3 counts = 0;
	if (all(id < grid)) {
		uint3 size;
		Source.GetDimensions(size.x, size.y, size.z);
		const uint2 first = id * size.xy / grid;
		const uint2 end = max((id + 1) * size.xy / grid, first + 1);
		float4 sum = 0;
		uint finiteTexels = 0;
		TEXEL value = 0;
#if defined(VOLUME)
		const uint layers = size.z;
#else
		const uint layers = 1;
#endif
		const uint2 cell = end - first;
		for (uint i = 0; i < cell.x * cell.y * layers; ++i) {
			const TEXEL texel = Source.Load(int4(first.x + i % cell.x, first.y + i / cell.x % cell.y, i / (cell.x * cell.y), 0));
			++counts.z;
#if defined(INTEGER)
			if (counts.z == 1)
				value = texel;
			least = min(least, texel);
			most = max(most, texel);
#else
			// By the bits: a compiler may assume there is no NaN.
			const uint4 bits = asuint(texel) & 0x7FFFFFFF;
			const bool4 nan = bits > 0x7F800000;
			const bool4 infinite = bits == 0x7F800000;
			counts.x += any(nan) ? 1 : 0;
			counts.y += any(infinite) ? 1 : 0;
			if (!any(nan) && !any(infinite)) {
				least = min(least, texel);
				most = max(most, texel);
				sum += texel;
				++finiteTexels;
			}
#endif
		}
#if defined(INTEGER)
		const uint4 halves = value & 0xFFFF;
#else
		const uint4 halves = finiteTexels ? f32tof16(sum / finiteTexels) : 0x7E00;
#endif
		const uint word = groups.x * groups.y * kGroupWords + (id.y * grid.x + id.x) * 2;
		Texels[word] = halves.x | halves.y << 16;
		Texels[word + 1] = halves.z | halves.w << 16;
	}
	CellLeast[index] = least;
	CellMost[index] = most;
	CellCounts[index] = counts;
	GroupMemoryBarrierWithGroupSync();
	if (index != 0)
		return;
	[loop] for (uint i = 1; i < kGroup * kGroup; ++i)
	{
		least = min(least, CellLeast[i]);
		most = max(most, CellMost[i]);
		counts += CellCounts[i];
	}
	const uint record = (group.y * groups.x + group.x) * kGroupWords;
	for (uint c = 0; c < 4; ++c) {
		Texels[record + c] = asuint(least[c]);
		Texels[record + 4 + c] = asuint(most[c]);
	}
	Texels[record + 8] = counts.x;
	Texels[record + 9] = counts.y;
	Texels[record + 10] = counts.z;
	Texels[record + 11] = 0;
}
