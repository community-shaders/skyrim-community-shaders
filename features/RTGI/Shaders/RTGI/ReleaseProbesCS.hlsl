#include "RTGI/Common.hlsli"

StructuredBuffer<uint> ProbeUse : register(t0);
RWBuffer<uint> ProbeTableRW : register(u0);
RWStructuredBuffer<uint2> ProbeCellRW : register(u1);
RWStructuredBuffer<uint> ProbeInfoRW : register(u2);
RWStructuredBuffer<uint> FreeProbesRW : register(u3);  // Their number, then their indices

// Releases the probes that the screen has not used lately, but for those around the camera, and those that their grid has left
// behind. A point outside a grid shares its table entry with one inside, which is free before MarkProbesCS.hlsl looks for it
[numthreads(64, 1, 1)] void main(uint probe : SV_DispatchThreadID) {
	uint2 cell = ProbeCellRW[probe];
	if (!(cell.y & RTGI::CELL_HELD))
		return;
	int3 coord = RTGI::UnpackCell(cell);
	uint grid = RTGI::ProbeGrid(ProbeInfoRW[probe]);
	int3 base = RTGI::GridBases[grid].xyz;
	bool inWindow = all(coord >= base) && all(coord < base + RTGI::GRID_SIDE);
	bool near = grid == 0 && all(coord >= RTGI::NearCorner) && all(coord < RTGI::NearCorner + RTGI::NEAR_COUNTS);
	if (inWindow && (near || RTGI::Frame - ProbeUse[probe] <= RTGI::KEPT_FRAMES))
		return;
	uint before;
	ProbeTableRW[RTGI::TablePlace(coord, grid)] = 0;
	ProbeCellRW[probe] = 0;
	ProbeInfoRW[probe] = 0;
	InterlockedAdd(FreeProbesRW[0], 1, before);
	FreeProbesRW[before + 1] = probe;
}
