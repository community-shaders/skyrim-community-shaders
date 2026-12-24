// Drawcall Limit Fix's physical openings (DCLF::Integrations::InteriorSun, Openings.cpp), the native counterpart of
// PhysicalOpenings.hlsl and OpeningShell.hlsl.
// - OPENING_SHELL: the room's static shell along one axis, nearest depth, its vertices pulled from the geometries' buffers.
// - OPENING_DETECT: finds the openings in that depth. Every step reads and writes one work buffer.
// - OPENING_DRAW: the found openings into a cascade's window entry map (WindowEntriesOrg.hlsl), before its panes.
//
// Work buffer, in words. Every map is a row-major array:
// - Per level: its nearest depth, then its rim (the depth sunlight spills in at), both floats.
// - Candidates: a cell's entry (EncodeEntry), 0 where the cell is no opening.
// - Regions: three words a cell (parent, rim edges, deep rim edges).
// - Passes: four words per refinement pass, its indirect group counts. A pass that changes a rim gives the next one its layer.
//
// Openings buffer, per axis: a 16-bit value a cell (Cell), two to a word, then the 8x8 tiles that have an open cell.
#include "Common/OrgResources.hlsli"

#if defined(OPENING_SHELL)

struct ShellShape
{
	float4 ToClip[3];     // rows: world to the grid's clip space
	uint2 VertexAddress;  // DeviceRef
	uint2 IndexAddress;   // DeviceRef
	uint2 VertexLayout;   // BSGraphics::VertexDesc
	uint VertexStride;
	uint FirstIndex;
	uint Placements;      // the frame's placement rows' heap index (DCLFPlacement)
	uint ObjectIndex;
	uint Diffuse;         // the diffuse texture's heap index
	uint Sampler;
	float4 UVTransform;   // scale in xy, offset in zw
	float AlphaThreshold; // below zero: no alpha test
};

#	define OPENINGS_ORG_RESOURCES(X) X(PUSH, ShellShape, Shape, 0)
ORG_PUSH_BLOCK(OPENINGS_ORG_RESOURCES(ORG_HANDLE))
OPENINGS_ORG_RESOURCES(ORG_RESOURCE)

#	define DCLF_PULLED_VERTICES
#	include "Common/DCLFVertexPull.hlsli"

// Mirrors DCLFPlacement (SceneRenderer/Gpu/FrameValues): World's rows first, absolute.
struct ShellPlacement
{
	float4 World[3];
	float4 Rest[7];
};

struct ShellVertex
{
	float4 Position: SV_Position;
	float2 UV: TEXCOORD0;
};

ShellVertex ShellVS(uint a_vertexID: SV_VertexID)
{
	DCLFDrawVertexLayout = Shape.VertexLayout;
	const uint indexNumber = Shape.FirstIndex + a_vertexID;
	const uint indexWord = DeviceLoad(uint, DeviceRefAdd(Shape.IndexAddress, (indexNumber * 2) & ~3u));
	const uint index = (indexNumber & 1) ? (indexWord >> 16) : (indexWord & 0xFFFF);
	DCLFStream first = { Shape.VertexAddress, Shape.VertexStride };
	DCLFStream second = { DeviceRef(0, 0), 0u };
	DCLFStreamsAt(index, first, second);
	const float4 positionMS = float4(DCLFPullPosition(first, second).xyz, 1);

	StructuredBuffer<ShellPlacement> placements = ResourceDescriptorHeap[Shape.Placements];
	const ShellPlacement placement = placements[Shape.ObjectIndex];
	const float4 positionWS = float4(dot(placement.World[0], positionMS), dot(placement.World[1], positionMS), dot(placement.World[2], positionMS), 1);

	ShellVertex output;
	output.Position = float4(dot(Shape.ToClip[0], positionWS), dot(Shape.ToClip[1], positionWS), dot(Shape.ToClip[2], positionWS), 1);
	output.UV = DCLFPullHalf2(1, first, second) * Shape.UVTransform.xy + Shape.UVTransform.zw;
	return output;
}

float ShellPS(ShellVertex a_input) : SV_Target0
{
	[branch] if (Shape.AlphaThreshold >= 0)
	{
		Texture2D<float4> diffuse = ResourceDescriptorHeap[Shape.Diffuse];
		SamplerState diffuseSampler = SamplerDescriptorHeap[Shape.Sampler];
		clip(diffuse.Sample(diffuseSampler, a_input.UV).a - Shape.AlphaThreshold);
	}
	return a_input.Position.z;
}

#elif defined(OPENING_DETECT)

struct OpeningStep
{
	uint2 Size;        // of the map the step writes
	uint2 SourceSize;  // of the finer (ReduceDepth) or coarser (FindRims) map it reads. Zero: none
	uint Depth;        // word offsets: the step's level
	uint Rim;
	uint Source;       // the finer level's depth, or the coarser level's rim
	uint Candidates;
	uint Regions;
	uint Passes;
	uint Pass;
	uint PassCount;
	float DepthDrop;   // in the grid's depth range
	uint RimCoverage;  // percent
	float MinimumSpan;  // in cells
	float MaximumSpan;  // in cells. Zero: no limit
	uint TraceRims;
	uint Cells;        // word offsets in Openings
	uint Tiles;
	uint Arguments;    // word offset of the axis's draw arguments
};

#	define OPENINGS_ORG_RESOURCES(X)                    \
		X(SRV, Texture2D<float>, ShellDepth, 0)         \
		X(UAV, RWStructuredBuffer<uint>, Work, 0)       \
		X(UAV, RWStructuredBuffer<uint>, Openings, 1)   \
		X(UAV, RWStructuredBuffer<uint>, DrawArguments, 2) \
		X(PUSH, OpeningStep, Step, 0)
ORG_PUSH_BLOCK(OPENINGS_ORG_RESOURCES(ORG_HANDLE))
OPENINGS_ORG_RESOURCES(ORG_RESOURCE)

static const uint NoRegion = 0xffffffffu;
static const uint RegionWords = 3u;
static const uint Reduction = 4u;
static const uint Tile = 16u;
static const uint Interior = 8u;
static const uint Halo = (Tile - Interior) / 2u;
static const uint SweepLimit = 48u;
static const int2 Neighbors[4] = { int2(-1, 0), int2(0, -1), int2(1, 0), int2(0, 1) };

uint Index(uint2 a_cell) { return a_cell.y * Step.Size.x + a_cell.x; }
bool Inside(int2 a_cell) { return all(a_cell >= 0) && all(a_cell < int2(Step.Size)); }
// Outside the grid reads as zero, the nearest depth, as a load past a texture's edge does.
float Depth(int2 a_cell) { return Inside(a_cell) ? asfloat(Work[Step.Depth + Index(a_cell)]) : 0; }
float Rim(int2 a_cell) { return Inside(a_cell) ? asfloat(Work[Step.Rim + Index(a_cell)]) : 0; }
uint Candidate(int2 a_cell) { return Inside(a_cell) ? Work[Step.Candidates + Index(a_cell)] : 0; }

// An entry: the rim's depth from bit 2, whether a measured rim encloses it (it passes the width filter) and whether it is the centre
// of a 3x3 block of entries. Never zero.
static const uint EntryMeasured = 1u;
static const uint EntryCentre = 2u;
static const float EntryDepths = 16777215.0;
uint EncodeEntry(float a_rim, bool a_measured) { return (((uint)round(saturate(a_rim) * EntryDepths) + 1u) << 2u) | (a_measured ? EntryMeasured : 0u); }
float EntryRim(uint a_entry) { return float((a_entry >> 2u) - 1u) / EntryDepths; }

bool FitsOpeningWidth(int2 a_cell, uint a_entry)
{
	bool wide = Step.MaximumSpan > 0 || (a_entry & EntryMeasured) != 0;
	[branch] if (!wide)
	{
		for (int y = -1; y <= 1; ++y)
			for (int x = -1; x <= 1; ++x)
				wide = wide || (Candidate(a_cell + int2(x, y)) & EntryCentre) != 0;
	}
	return wide;
}

/// The work buffer's first level from the raster, and the axis's draw with no tiles.
[numthreads(8, 8, 1)] void LoadShell(uint2 a_cell: SV_DispatchThreadID) {
	if (any(a_cell >= Step.Size))
		return;
	Work[Step.Depth + Index(a_cell)] = asuint(ShellDepth.Load(int3(a_cell, 0)));
	if (all(a_cell == 0)) {
		DrawArguments[Step.Arguments] = 8 * 8 * 6;
		DrawArguments[Step.Arguments + 1] = 0;
		DrawArguments[Step.Arguments + 2] = 0;
		DrawArguments[Step.Arguments + 3] = 0;
	}
}

/// The refinement's group counts: the first pass runs, each later one only when the pass before it changed a rim.
[numthreads(64, 1, 1)] void ResetPasses(uint a_pass: SV_DispatchThreadID) {
	if (a_pass > Step.PassCount)
		return;
	const uint at = Step.Passes + a_pass * 4;
	Work[at] = (Step.Size.x + Interior - 1) / Interior;
	Work[at + 1] = (Step.Size.y + Interior - 1) / Interior;
	Work[at + 2] = a_pass == 0 ? 1 : 0;
	Work[at + 3] = 0;
}

[numthreads(8, 8, 1)] void ReduceDepth(uint2 a_cell: SV_DispatchThreadID) {
	if (any(a_cell >= Step.Size))
		return;
	float shallowest = 1;
	for (uint y = 0; y < Reduction; ++y)
		for (uint x = 0; x < Reduction; ++x) {
			const uint2 from = min(a_cell * Reduction + uint2(x, y), Step.SourceSize - 1);
			shallowest = min(shallowest, asfloat(Work[Step.Source + from.y * Step.SourceSize.x + from.x]));
		}
	Work[Step.Depth + Index(a_cell)] = asuint(shallowest);
}

groupshared float EscapeDepth[Tile * Tile];
groupshared uint Changed;

// A route to the map's boundary keeps an unenclosed depth step from admitting sunlight. The refinement works in place: a rim only ever
// rises towards its final depth, so a neighbour read before or after its write gives the same result in the end.
void PropagateRims(uint2 a_group, uint2 a_local, uint a_index, bool a_refine)
{
	const int2 p = int2(a_group * Interior + a_local) - int(Halo);
	const uint2 q = clamp(p, 0, int2(Step.Size) - 1);
	const float depth = Depth(q);
	float seed = 0;
	if (a_refine)
		seed = Rim(q);
	else if (Step.SourceSize.x) {
		const uint2 from = min(q / Reduction, Step.SourceSize - 1);
		seed = asfloat(Work[Step.Source + from.y * Step.SourceSize.x + from.x]);
	}
	const bool outside = any(p <= 0) || any(p >= int2(Step.Size) - 1);
	const bool edge = any(a_local == 0) || any(a_local == Tile - 1);
	EscapeDepth[a_index] = outside ? depth : seed;
	GroupMemoryBarrierWithGroupSync();
	bool settled = false;
	[loop] for (uint sweep = 0; sweep < SweepLimit; ++sweep)
	{
		const float before = EscapeDepth[a_index];
		float next = before;
		if (!outside && !edge) {
			const float adjacent = max(max(EscapeDepth[a_index - 1], EscapeDepth[a_index + 1]), max(EscapeDepth[a_index - Tile], EscapeDepth[a_index + Tile]));
			next = min(depth, max(before, adjacent));
		}
		if (a_index == 0)
			Changed = 0;
		GroupMemoryBarrierWithGroupSync();
		EscapeDepth[a_index] = next;
		if (next > before)
			InterlockedOr(Changed, 1);
		GroupMemoryBarrierWithGroupSync();
		settled = Changed == 0;
		GroupMemoryBarrierWithGroupSync();
		if (settled)
			break;
	}
	if (all(a_local >= Halo) && all(a_local < Halo + Interior) && Inside(p)) {
		const float result = EscapeDepth[a_index];
		if (!a_refine || result > seed)
			Work[Step.Rim + Index(p)] = asuint(result);
		if (a_refine && result > seed)
			InterlockedOr(Work[Step.Passes + (Step.Pass + 1) * 4 + 2], 1);
	}
}

[numthreads(Tile, Tile, 1)] void FindRims(uint2 a_group: SV_GroupID, uint2 a_local: SV_GroupThreadID, uint a_index: SV_GroupIndex) {
	PropagateRims(a_group, a_local, a_index, false);
}

[numthreads(Tile, Tile, 1)] void RefineRims(uint2 a_group: SV_GroupID, uint2 a_local: SV_GroupThreadID, uint a_index: SV_GroupIndex) {
	PropagateRims(a_group, a_local, a_index, true);
}

bool InBasin(int2 a_cell, float a_rim) { return Depth(a_cell) > a_rim && Rim(a_cell) == a_rim; }
uint RegionAt(uint a_node) { return Step.Regions + a_node * RegionWords; }

[numthreads(8, 8, 1)] void SeedRegions(uint2 a_cell: SV_DispatchThreadID) {
	if (any(a_cell >= Step.Size))
		return;
	const float rim = Rim(a_cell);
	uint parent = NoRegion;
	if (InBasin(a_cell, rim)) {
		parent = Index(a_cell);
		if (InBasin(int2(a_cell) + Neighbors[1], rim))
			parent -= Step.Size.x;
		else if (InBasin(int2(a_cell) + Neighbors[0], rim))
			--parent;
	}
	const uint at = RegionAt(Index(a_cell));
	Work[at] = parent;
	Work[at + 1] = 0;
	Work[at + 2] = 0;
}

uint ParentOf(uint a_node)
{
	uint parent;
	InterlockedAdd(Work[RegionAt(a_node)], 0, parent);
	return parent;
}

uint FindRoot(uint a_node)
{
	uint node = a_node;
	[loop] while (true)
	{
		const uint parent = ParentOf(node);
		if (parent == node)
			break;
		const uint grandparent = ParentOf(parent);
		InterlockedMin(Work[RegionAt(node)], grandparent);
		node = grandparent;
	}
	return node;
}

[numthreads(8, 8, 1)] void JoinRegions(uint2 a_cell: SV_DispatchThreadID) {
	if (any(a_cell >= Step.Size))
		return;
	const float rim = Rim(a_cell);
	if (!InBasin(a_cell, rim) || InBasin(int2(a_cell) - 1, rim) || !InBasin(int2(a_cell) + Neighbors[0], rim) || !InBasin(int2(a_cell) + Neighbors[1], rim))
		return;
	uint a = Index(a_cell) - 1, b = Index(a_cell) - Step.Size.x;
	[loop] while (true)
	{
		a = FindRoot(a);
		b = FindRoot(b);
		if (a == b)
			break;
		const uint hi = max(a, b), lo = min(a, b);
		uint previous;
		InterlockedCompareExchange(Work[RegionAt(hi)], hi, lo, previous);
		if (previous == hi)
			break;
		a = previous;
		b = lo;
	}
}

[numthreads(8, 8, 1)] void MeasureRims(uint2 a_cell: SV_DispatchThreadID) {
	if (any(a_cell >= Step.Size))
		return;
	const float rim = Rim(a_cell);
	if (!InBasin(a_cell, rim))
		return;
	const uint root = FindRoot(Index(a_cell));
	InterlockedMin(Work[RegionAt(Index(a_cell))], root);
	const float depth = Depth(a_cell);
	uint edges = 0, deep = 0;
	for (uint i = 0; i < 4; ++i) {
		const int2 neighbor = int2(a_cell) + Neighbors[i];
		if (!InBasin(neighbor, rim)) {
			++edges;
			deep += depth - Depth(neighbor) >= Step.DepthDrop ? 1 : 0;
		}
	}
	if (edges > 0) {
		InterlockedAdd(Work[RegionAt(root) + 1], edges);
		InterlockedAdd(Work[RegionAt(root) + 2], deep);
	}
}

static const int2 SpanAxes[4] = { int2(1, 0), int2(0, 1), int2(1, 1), int2(-1, 1) };

bool FindLocalRim(int2 a_cell, float a_depth, inout float a_rim, out bool a_meetsMinWidth)
{
	const bool limitWidth = Step.MaximumSpan > 0;
	const float searchSpan = limitWidth ? Step.MaximumSpan : length(float2(Step.Size));
	float shortest = searchSpan + 1;
	float entry = a_rim;
	for (uint axis = 0; axis < 4; ++axis) {
		const int2 direction = SpanAxes[axis];
		const float spacing = length(float2(direction));
		const int limit = int(floor(min(searchSpan, shortest) / spacing));
		int2 distanceToEdge = 0;
		float2 edgeDepth = 0;
		float2 outerDepth = 0;
		[loop] for (int reach = 1; reach <= limit; ++reach)
		{
			const int2 offset = reach * direction;
			if ((!distanceToEdge.x && !Inside(a_cell + offset)) || (!distanceToEdge.y && !Inside(a_cell - offset)))
				break;
			for (uint side = 0; side < 2; ++side) {
				const int2 q = a_cell + (side == 0 ? offset : -offset);
				if (!distanceToEdge[side]) {
					const float sampleDepth = Depth(q);
					if (limitWidth ? a_depth - sampleDepth >= Step.DepthDrop : sampleDepth <= a_rim) {
						distanceToEdge[side] = reach;
						edgeDepth[side] = sampleDepth;
						const int2 outer = q + (side == 0 ? direction : -direction);
						outerDepth[side] = Inside(outer) ? min(sampleDepth, Depth(outer)) : sampleDepth;
					}
				}
			}
			if (all(distanceToEdge != 0)) {
				const float span = (distanceToEdge.x + distanceToEdge.y - 1) * spacing;
				if (span < shortest) {
					shortest = span;
					entry = limitWidth ? max(a_rim, max(edgeDepth.x, edgeDepth.y)) : a_rim;
					// Both sides must rise above the spill level to place the entry at a raised lip.
					const float lip = max(outerDepth.x, outerDepth.y);
					if (a_rim - lip >= Step.DepthDrop)
						entry = lip;
				}
				break;
			}
		}
	}
	a_rim = entry;
	a_meetsMinWidth = shortest >= Step.MinimumSpan && shortest <= searchSpan;
	return !limitWidth || a_meetsMinWidth;
}

[numthreads(8, 8, 1)] void ClassifyOpenings(uint2 a_cell: SV_DispatchThreadID) {
	if (any(a_cell >= Step.Size))
		return;
	const float depth = Depth(a_cell);
	float rim = Rim(a_cell);
	const uint root = Work[RegionAt(Index(a_cell))];
	bool complete = false;
	if (root != NoRegion) {
		const uint edges = Work[RegionAt(root) + 1], deep = Work[RegionAt(root) + 2];
		complete = edges > 0 && deep * 100 >= edges * Step.RimCoverage;
	}
	bool open = complete || depth - rim >= Step.DepthDrop;
	bool meetsMinWidth = false;
	[branch] if (open)
		open = FindLocalRim(int2(a_cell), depth, rim, meetsMinWidth);
	Work[Step.Candidates + Index(a_cell)] = open ? EncodeEntry(rim, complete && meetsMinWidth) : 0;
}

/// Marks the entries whose eight neighbours are entries too. Only entries are written, so none becomes or stops being one.
[numthreads(8, 8, 1)] void FindWideCenters(uint2 a_cell: SV_DispatchThreadID) {
	if (any(a_cell >= Step.Size))
		return;
	bool wide = true;
	for (int y = -1; y <= 1; ++y)
		for (int x = -1; x <= 1; ++x)
			wide = wide && Candidate(int2(a_cell) + int2(x, y)) != 0;
	if (wide)
		InterlockedOr(Work[Step.Candidates + Index(a_cell)], EntryCentre);
}

/// Into the rims, which nothing reads after the classification.
[numthreads(8, 8, 1)] void ExtendOpeningRims(uint2 a_cell: SV_DispatchThreadID) {
	if (any(a_cell >= Step.Size))
		return;
	const uint at = Step.Rim + Index(a_cell);
	const uint center = Candidate(a_cell);
	if (center != 0 && FitsOpeningWidth(a_cell, center)) {
		Work[at] = center;
		return;
	}
	// Give the native depth edge one cell of support on either side of the sampled outline.
	float sum = 0;
	uint count = 0;
	for (int y = -1; y <= 1; ++y)
		for (int x = -1; x <= 1; ++x) {
			const int2 q = int2(a_cell) + int2(x, y);
			const uint entry = Candidate(q);
			if (entry != 0 && FitsOpeningWidth(q, entry)) {
				sum += EntryRim(entry);
				++count;
			}
		}
	Work[at] = count ? EncodeEntry(sum / max(count, 1u), true) : 0;
}

groupshared uint TileCells[Interior * Interior];
groupshared uint TileOpen;

/// One group a tile of the kept result. Cell in OPENING_DRAW reads it.
[numthreads(Interior, Interior, 1)] void StoreOpenings(uint2 a_group: SV_GroupID, uint2 a_local: SV_GroupThreadID, uint2 a_cell: SV_DispatchThreadID, uint a_index: SV_GroupIndex) {
	if (a_index == 0)
		TileOpen = 0;
	GroupMemoryBarrierWithGroupSync();
	const uint entry = !Inside(a_cell) ? 0 : Step.TraceRims ? Work[Step.Rim + Index(a_cell)] : Candidate(a_cell);
	const bool open = entry != 0 && (Step.TraceRims || FitsOpeningWidth(a_cell, entry));
	TileCells[a_index] = entry == 0 ? 0 : ((uint)round(EntryRim(entry) * 32766.0) + 1u) | (open ? 0x8000u : 0u);
	if (open)
		InterlockedOr(TileOpen, 1);
	GroupMemoryBarrierWithGroupSync();
	if (Inside(a_cell) && (a_local.x & 1) == 0)
		Openings[Step.Cells + (Index(a_cell) >> 1)] = TileCells[a_index] | (TileCells[a_index + 1] << 16);
	if (a_index == 0 && TileOpen) {
		uint at;
		InterlockedAdd(DrawArguments[Step.Arguments + 1], 1, at);
		Openings[Step.Tiles + at] = a_group.x | (a_group.y << 16);
	}
}

#elif defined(OPENING_DRAW)

struct OpeningDraw
{
	float4 ToWorld[3];  // rows: grid cell in xy and rim depth in z, to the world
	uint2 ViewFrame;    // the shadow view's VS_PerFrame copy (DeviceRef)
	uint Openings;      // the openings buffer's heap index
	uint Cells;         // word offsets in it
	uint Tiles;
	uint Width;         // the grid's
	uint Height;
	float Clearance;    // how far behind a traced rim its sunlight starts, in world units
};

#	define OPENINGS_ORG_RESOURCES(X) X(PUSH, OpeningDraw, Opening, 0)
ORG_PUSH_BLOCK(OPENINGS_ORG_RESOURCES(ORG_HANDLE))
OPENINGS_ORG_RESOURCES(ORG_RESOURCE)

#	define INTERIOR_SUN_WINDOWS
#	include "Common/DeviceRef.hlsli"
#	include "Common/WindowShadow.hlsli"

// VS_PerFrame (Common/FrameBuffer.hlsli): CameraViewProj at c8, CameraPosAdjust at c40.
static const uint kViewProjBytes = 8 * 16;
static const uint kPosAdjustBytes = 40 * 16;

struct OpeningVertex
{
	float4 Position: SV_Position;
	float2 Depth: TEXCOORD0;  // clip z and w
	nointerpolation float Clearance: TEXCOORD1;
	float ClipDistance: SV_ClipDistance0;
};

float4 LoadRow(DeviceRef a_ref, uint a_byte) { return asfloat(DeviceLoad(uint4, DeviceRefAdd(a_ref, a_byte))); }

/// A cell's rim as 1 to 32767 over the grid's depth range, with bit 15 on the cells sunlight enters by. 0: no opening.
uint Cell(int2 a_cell)
{
	if (any(a_cell < 0) || a_cell.x >= int(Opening.Width) || a_cell.y >= int(Opening.Height))
		return 0;
	StructuredBuffer<uint> openings = ResourceDescriptorHeap[Opening.Openings];
	const uint index = uint(a_cell.y) * Opening.Width + uint(a_cell.x);
	return (openings[Opening.Cells + (index >> 1)] >> ((index & 1) * 16)) & 0xFFFFu;
}

float CornerRim(int2 a_corner)
{
	float sum = 0;
	uint count = 0;
	for (int y = -1; y <= 0; ++y)
		for (int x = -1; x <= 0; ++x) {
			const uint cell = Cell(a_corner + int2(x, y));
			if (cell != 0) {
				sum += float((cell & 0x7FFFu) - 1u) / 32766.0;
				++count;
			}
		}
	return sum / max(count, 1u);
}

/// An instance is a tile, six vertices a cell.
OpeningVertex OpeningVS(uint a_vertexID: SV_VertexID, uint a_instance: SV_InstanceID)
{
	static const uint2 corners[6] = { uint2(0, 0), uint2(1, 0), uint2(0, 1), uint2(0, 1), uint2(1, 0), uint2(1, 1) };
	StructuredBuffer<uint> openings = ResourceDescriptorHeap[Opening.Openings];
	const uint tile = openings[Opening.Tiles + a_instance];
	const uint quad = a_vertexID / 6;
	const int2 cell = int2(tile & 0xFFFFu, tile >> 16) * 8 + int2(quad & 7u, quad >> 3);

	OpeningVertex output;
	output.Position = float4(0, 0, 0, 1);
	output.Depth = float2(0, 1);
	output.Clearance = 0;
	output.ClipDistance = -1;
	if ((Cell(cell) & 0x8000u) == 0)
		return output;

	const int2 corner = cell + int2(corners[a_vertexID % 6]);
	const float4 grid = float4(corner, CornerRim(corner), 1);
	const float3 posAdjust = LoadRow(Opening.ViewFrame, kPosAdjustBytes).xyz;
	const float4x4 viewProj = float4x4(LoadRow(Opening.ViewFrame, kViewProjBytes), LoadRow(Opening.ViewFrame, kViewProjBytes + 16), LoadRow(Opening.ViewFrame, kViewProjBytes + 32),
		LoadRow(Opening.ViewFrame, kViewProjBytes + 48));
	const float4 positionWS = float4(float3(dot(Opening.ToWorld[0], grid), dot(Opening.ToWorld[1], grid), dot(Opening.ToWorld[2], grid)) - posAdjust, 1);
	output.Position = mul(viewProj, positionWS);
	output.Depth = output.Position.zw;
	output.Clearance = Opening.Clearance * length(viewProj[2].xyz);
	// An opening sunward of the cascade still lights receivers inside it, as a pane does (WindowEntriesOrg.hlsl).
	output.ClipDistance = output.Position.w - output.Position.z;
	output.Position.z = 0;
	return output;
}

float OpeningPS(OpeningVertex a_input) : SV_Target0
{
	const float rim = a_input.Depth.x / a_input.Depth.y;
	const float depth = a_input.Clearance > 0 ? max(rim, 0.0) + a_input.Clearance : rim;
	// Transmit-only: an opening is a hole, so every caster around it still casts.
	return WindowShadow::EncodePane(depth, 0.0, 0.5, true);
}

#endif
