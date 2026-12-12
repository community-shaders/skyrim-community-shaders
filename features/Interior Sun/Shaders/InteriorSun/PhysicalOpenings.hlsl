#include "Common/WindowShadow.hlsli"

cbuffer Openings : register(b0)
{
	uint ShadowSlice;
	float NormalizedDepthDrop;
	uint2 ShadowSize;
	uint MinimumRimCoverage;
	uint2 GridSize;
	uint PreviewSize;
	row_major float4x4 GridToShadow;
	float MinimumSpan;
	float MaximumSpan;
	uint TraceRims;
};

Texture2DArray<float> ShadowDepth : register(t0);
Texture2D<float> DepthGrid : register(t1);
Texture2D<float> BoundaryDepth : register(t2);
Texture2D<float> WideCenters : register(t3);

bool FitsOpeningWidth(int2 p, float entry)
{
	bool wide = MaximumSpan > 0 || (TraceRims && WindowShadow::Open(entry));
	[branch] if (!wide)
	{
		[unroll] for (int y = -1; y <= 1; ++y)
			[unroll] for (int x = -1; x <= 1; ++x)
				wide = wide || WideCenters.Load(int3(p + int2(x, y), 0)) > 0;
	}
	return wide;
}

struct Region
{
	uint parent;
	uint rimEdges;
	uint deepEdges;
};

static const uint NoRegion = 0xffffffff;
static const uint PackedDepthMax = 0xffffu;

#ifdef OPENING_REGIONS
globallycoherent RWStructuredBuffer<Region> Regions : register(u0);
static const int2 Neighbors[] = { int2(-1, 0), int2(0, -1), int2(1, 0), int2(0, 1) };

uint Index(uint2 p)
{
	return p.y * GridSize.x + p.x;
}

bool InBasin(int2 p, float rim)
{
	float depth = DepthGrid.Load(int3(p, 0));
	return depth > rim && BoundaryDepth.Load(int3(p, 0)) == rim;
}

[numthreads(8, 8, 1)] void SeedRegions(uint2 p : SV_DispatchThreadID) {
	if (any(p >= GridSize))
		return;
	float rim = BoundaryDepth.Load(int3(p, 0));
	uint parent = NoRegion;
	if (InBasin(p, rim)) {
		parent = Index(p);
		if (InBasin(int2(p) + Neighbors[1], rim))
			parent -= GridSize.x;
		else if (InBasin(int2(p) + Neighbors[0], rim))
			--parent;
	}
	Region region = { parent, 0, 0 };
	Regions[Index(p)] = region;
}

uint FindRoot(uint node)
{
	[allow_uav_condition] while (true)
	{
		uint parent;
		InterlockedAdd(Regions[node].parent, 0, parent);
		if (parent == node)
			return node;
		uint grandparent;
		InterlockedAdd(Regions[parent].parent, 0, grandparent);
		InterlockedMin(Regions[node].parent, grandparent);
		node = grandparent;
	}
	return node;
}

[numthreads(8, 8, 1)] void JoinRegions(uint2 p : SV_DispatchThreadID) {
	if (any(p >= GridSize))
		return;
	float rim = BoundaryDepth.Load(int3(p, 0));
	if (!InBasin(p, rim) || InBasin(int2(p) - 1, rim) || !InBasin(int2(p) + Neighbors[0], rim) || !InBasin(int2(p) + Neighbors[1], rim))
		return;
	uint a = Index(p) - 1, b = Index(p) - GridSize.x;
	[allow_uav_condition] while (true)
	{
		a = FindRoot(a);
		b = FindRoot(b);
		if (a == b)
			break;
		uint hi = max(a, b), lo = min(a, b), previous;
		InterlockedCompareExchange(Regions[hi].parent, hi, lo, previous);
		if (previous == hi)
			break;
		a = previous;
		b = lo;
	}
}

	[numthreads(8, 8, 1)] void MeasureRims(uint2 p : SV_DispatchThreadID)
{
	if (any(p >= GridSize))
		return;
	float rim = BoundaryDepth.Load(int3(p, 0));
	if (!InBasin(p, rim))
		return;
	uint root = FindRoot(Index(p));
	InterlockedMin(Regions[Index(p)].parent, root);
	float depth = DepthGrid.Load(int3(p, 0));
	uint edges = 0, deep = 0;
	[unroll] for (uint i = 0; i < 4; ++i)
	{
		int2 neighbor = int2(p) + Neighbors[i];
		if (!InBasin(neighbor, rim)) {
			++edges;
			deep += depth - DepthGrid.Load(int3(neighbor, 0)) >= NormalizedDepthDrop;
		}
	}
	if (edges > 0) {
		InterlockedAdd(Regions[root].rimEdges, edges);
		InterlockedAdd(Regions[root].deepEdges, deep);
	}
}
#elif !defined(OPENING_COMPOSITE) && !defined(OPENING_CELLS)
RWTexture2D<float> Result : register(u0);

static const uint Reduction = 4;
static const uint Tile = 16;
static const uint Interior = 8;
static const uint Halo = (Tile - Interior) / 2;
static const uint SweepLimit = 48;

[numthreads(8, 8, 1)] void ReduceDepth(uint2 p : SV_DispatchThreadID) {
	uint2 size, source;
	Result.GetDimensions(size.x, size.y);
	DepthGrid.GetDimensions(source.x, source.y);
	if (any(p >= size))
		return;
	float shallowest = 1;
	[unroll] for (uint y = 0; y < Reduction; ++y)
		[unroll] for (uint x = 0; x < Reduction; ++x)
			shallowest = min(shallowest, DepthGrid.Load(int3(min(p * Reduction + uint2(x, y), source - 1), 0)));
	Result[p] = shallowest;
}

groupshared float EscapeDepth[Tile * Tile];
groupshared uint Changed;
RWStructuredBuffer<uint> RimChanges : register(u1);

// A route to the map boundary keeps an unenclosed depth step from admitting sunlight.
void PropagateRims(uint2 group, uint2 local, uint idx, bool refine)
{
	uint2 size;
	DepthGrid.GetDimensions(size.x, size.y);
	int2 p = int2(group * Interior + local) - int(Halo);
	uint2 q = clamp(p, 0, int2(size) - 1);
	float depth = DepthGrid.Load(int3(q, 0));
	float seed = refine ? BoundaryDepth.Load(int3(q, 0)) : BoundaryDepth.Load(int3(q / Reduction, 0));
	bool outside = any(p <= 0) || any(p >= int2(size) - 1);
	bool edge = any(local == 0) || any(local == Tile - 1);
	EscapeDepth[idx] = outside ? depth : seed;
	GroupMemoryBarrierWithGroupSync();
	bool settled = false;
	[loop] for (uint step = 0; step < SweepLimit; ++step)
	{
		float before = EscapeDepth[idx];
		float next = before;
		if (!outside && !edge) {
			float adjacent = max(max(EscapeDepth[idx - 1], EscapeDepth[idx + 1]), max(EscapeDepth[idx - Tile], EscapeDepth[idx + Tile]));
			next = min(depth, max(before, adjacent));
		}
		if (idx == 0)
			Changed = 0;
		GroupMemoryBarrierWithGroupSync();
		EscapeDepth[idx] = next;
		if (next > before)
			InterlockedOr(Changed, 1);
		GroupMemoryBarrierWithGroupSync();
		settled = Changed == 0;
		GroupMemoryBarrierWithGroupSync();
		if (settled)
			break;
	}
	if (all(local >= Halo) && all(local < Halo + Interior) && all(p >= 0) && all(p < int2(size))) {
		Result[p] = EscapeDepth[idx];
		if (refine && EscapeDepth[idx] > seed)
			InterlockedOr(RimChanges[0], 1);
	}
}

[numthreads(Tile, Tile, 1)] void FindRims(uint2 group : SV_GroupID, uint2 local : SV_GroupThreadID, uint idx : SV_GroupIndex) {
	PropagateRims(group, local, idx, false);
}

	[numthreads(Tile, Tile, 1)] void RefineRims(uint2 group : SV_GroupID, uint2 local : SV_GroupThreadID, uint idx : SV_GroupIndex)
{
	PropagateRims(group, local, idx, true);
}

StructuredBuffer<Region> MeasuredRegions : register(t3);

static const int2 SpanAxes[] = { int2(1, 0), int2(0, 1), int2(1, 1), int2(-1, 1) };

bool FindLocalRim(int2 p, float depth, inout float rim, out bool meetsMinWidth)
{
	bool limitWidth = MaximumSpan > 0;
	float searchSpan = limitWidth ? MaximumSpan : length(float2(GridSize));
	float shortest = searchSpan + 1;
	float entry = rim;
	[unroll] for (uint axis = 0; axis < 4; ++axis)
	{
		int2 direction = SpanAxes[axis];
		float spacing = length(float2(direction));
		int limit = int(floor(min(searchSpan, shortest) / spacing));
		int2 distanceToEdge = 0;
		float2 edgeDepth = 0;
		float2 outerDepth = 0;
		[loop] for (int step = 1; step <= limit; ++step)
		{
			int2 offset = step * direction;
			if ((!distanceToEdge.x && any(uint2(p + offset) >= GridSize)) ||
				(!distanceToEdge.y && any(uint2(p - offset) >= GridSize)))
				break;
			[unroll] for (uint side = 0; side < 2; ++side)
			{
				int2 q = p + (side == 0 ? offset : -offset);
				if (!distanceToEdge[side]) {
					float sampleDepth = DepthGrid.Load(int3(q, 0));
					if (limitWidth ? depth - sampleDepth >= NormalizedDepthDrop : sampleDepth <= rim) {
						distanceToEdge[side] = step;
						edgeDepth[side] = sampleDepth;
						int2 outer = q + (side == 0 ? direction : -direction);
						outerDepth[side] = all(uint2(outer) < GridSize) ? min(sampleDepth, DepthGrid.Load(int3(outer, 0))) : sampleDepth;
					}
				}
			}
			if (all(distanceToEdge)) {
				float span = (distanceToEdge.x + distanceToEdge.y - 1) * spacing;
				if (span < shortest) {
					shortest = span;
					entry = limitWidth ? max(rim, max(edgeDepth.x, edgeDepth.y)) : rim;
					// Both sides must rise above the spill level to place the entry at a raised lip.
					float lip = max(outerDepth.x, outerDepth.y);
					if (rim - lip >= NormalizedDepthDrop)
						entry = lip;
				}
				break;
			}
		}
	}
	rim = entry;
	meetsMinWidth = shortest >= MinimumSpan && shortest <= searchSpan;
	return !limitWidth || meetsMinWidth;
}

[numthreads(8, 8, 1)] void ClassifyOpenings(uint2 p : SV_DispatchThreadID) {
	if (any(p >= GridSize))
		return;
	float depth = DepthGrid.Load(int3(p, 0));
	float rim = BoundaryDepth.Load(int3(p, 0));
	uint root = MeasuredRegions[p.y * GridSize.x + p.x].parent;
	bool complete = false;
	if (root != NoRegion) {
		Region region = MeasuredRegions[root];
		complete = region.rimEdges > 0 && region.deepEdges * 100 >= region.rimEdges * MinimumRimCoverage;
	}
	bool open = complete || depth - rim >= NormalizedDepthDrop;
	bool meetsMinWidth = false;
	[branch] if (open)
		open = FindLocalRim(int2(p), depth, rim, meetsMinWidth);
	// The open bit lets a measured, enclosed gap pass the coarse grid's width filter.
	Result[p] = open ? WindowShadow::Encode(rim, complete && meetsMinWidth) : 0;
}

	[numthreads(8, 8, 1)] void FindWideCenters(uint2 p : SV_DispatchThreadID)
{
	uint2 size;
	Result.GetDimensions(size.x, size.y);
	if (any(p >= size))
		return;
	bool wide = all(p > 0) && all(p + 1 < size);
	[unroll] for (int y = -1; y <= 1; ++y)
		[unroll] for (int x = -1; x <= 1; ++x)
			wide = wide && DepthGrid.Load(int3(int2(p) + int2(x, y), 0)) != 0;
	Result[p] = wide;
}

[numthreads(8, 8, 1)] void ExtendOpeningRims(uint2 p : SV_DispatchThreadID) {
	if (any(p >= GridSize))
		return;
	float center = DepthGrid.Load(int3(p, 0));
	if (center != 0 && FitsOpeningWidth(p, center)) {
		Result[p] = center;
		return;
	}

	// Give the native depth edge one cell of support on either side of the sampled outline.
	float sum = 0;
	uint count = 0;
	[unroll] for (int y = -1; y <= 1; ++y)
		[unroll] for (int x = -1; x <= 1; ++x)
	{
		int2 q = int2(p) + int2(x, y);
		float entry = DepthGrid.Load(int3(q, 0));
		if (entry != 0 && FitsOpeningWidth(q, entry)) {
			sum += WindowShadow::EntryDepth(entry) - 1.0;
			++count;
		}
	}
	Result[p] = count ? WindowShadow::Encode(sum / max(count, 1u), true) : 0;
}

#elif defined(OPENING_CELLS)
AppendStructuredBuffer<uint3> Cells : register(u0);

uint CornerDepth(int2 corner)
{
	float sum = 0;
	uint count = 0;
	[unroll] for (int y = -1; y <= 0; ++y)
		[unroll] for (int x = -1; x <= 0; ++x)
	{
		float entry = DepthGrid.Load(int3(corner + int2(x, y), 0));
		if (entry != 0) {
			sum += WindowShadow::EntryDepth(entry) - 1.0;
			++count;
		}
	}
	return (uint)round(saturate(sum / max(count, 1u)) * PackedDepthMax);
}

[numthreads(8, 8, 1)] void OpeningEntries(uint2 p : SV_DispatchThreadID) {
	if (any(p >= GridSize))
		return;
	float entry = DepthGrid.Load(int3(p, 0));
	if (entry == 0)
		return;
	if (TraceRims || FitsOpeningWidth(p, entry)) {
		uint bottom = CornerDepth(p) | (CornerDepth(p + uint2(1, 0)) << 16);
		uint top = CornerDepth(p + uint2(0, 1)) | (CornerDepth(p + 1) << 16);
		Cells.Append(uint3(p.x | (p.y << 16), bottom, top));
	}
}

#else
float4 PreviewShadowMap(float4 position : SV_Position) : SV_Target
{
	uint2 pixel = uint2(position.xy);
	uint2 first = pixel * ShadowSize / PreviewSize;
	uint2 end = max(first + 1, (pixel + 1) * ShadowSize / PreviewSize);
	for (uint y = first.y; y < end.y; ++y)
		for (uint x = first.x; x < end.x; ++x)
			if (WindowShadow::Open(DepthGrid.Load(int3(x, y, 0))))
				return float4(1.0, 0.45, 0.0, 1.0);
	float depth = ShadowDepth.Load(int4((first + end - 1) / 2, ShadowSlice, 0));
	return float4(depth.xxx, 1);
}

StructuredBuffer<uint3> ApertureCells : register(t0);

struct OpeningVertex
{
	float4 position: SV_Position;
	float depth: TEXCOORD0;
	float clipDistance: SV_ClipDistance0;
};

OpeningVertex ProjectOpening(uint vertex : SV_VertexID, uint instance : SV_InstanceID)
{
	uint3 cell = ApertureCells[instance];
	float2 corner = float2(vertex & 1u, vertex >> 1u);
	float2 grid = uint2(cell.x & 0xffffu, cell.x >> 16u) + corner;
	uint row = vertex < 2 ? cell.y : cell.z;
	float rim = float((row >> (16 * (vertex & 1u))) & PackedDepthMax) / PackedDepthMax;
	float4 position = mul(float4(grid, rim, 1), GridToShadow);
	OpeningVertex result;
	result.depth = position.z / position.w;
	result.clipDistance = position.w - position.z;
	result.position = float4(position.xy, 0, position.w);
	return result;
}

float MergeEntries(OpeningVertex input) : SV_Target
{
	int2 pixel = int2(input.position.xy);
	float cutoff = NormalizedDepthDrop > 0 ? max(0.0, input.depth) + NormalizedDepthDrop : input.depth;
	// A clear shadow texel has no receiver and would admit light beyond the interior shell.
	float depth = ShadowDepth.Load(int4(pixel, ShadowSlice, 0));
	if (DepthGrid.Load(int3(pixel, 0)) != 0 || depth == 1.0 || depth < cutoff)
		discard;
	return WindowShadow::Encode(input.depth, true);
}

float CloseShadowDepth(float4 position : SV_Position) : SV_Depth
{
	if (WindowShadow::Open(DepthGrid.Load(int3(int2(position.xy), 0))))
		discard;
	return 0;
}
#endif
