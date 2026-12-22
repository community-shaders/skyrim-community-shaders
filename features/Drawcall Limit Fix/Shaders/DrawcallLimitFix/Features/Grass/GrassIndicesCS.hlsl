// Drawcall Limit Fix. Grass's index arena. A group per mesh slot copies the mesh's R16 indices word by word from its leased index
// buffer to its range of the arena, which the grass draws bind as their index buffer. A slot without a mesh or without a range copies
// nothing.

#include "Common/DeviceRef.hlsli"

// Must match GrassIndicesConstants in GrassTables.h.
cbuffer GrassIndicesConstants : register(b0)
{
	uint MeshesIndex;  // ByteAddressBuffer: GrassInstances::MeshRow per mesh slot
	uint ArenaIndex;   // RWByteAddressBuffer: the arena's 16-bit indices
	uint MeshSlots;    // the slots the dispatch covers
	uint Padding0;
}

// GrassLayout.h, MeshRow: the index ref at 8, the index count at 24, the first index at 32.
static const uint kMeshRowBytes = 48;
static const uint kNoIndices = 0xFFFFFFFFu;

[numthreads(64, 1, 1)] void main(uint3 group : SV_GroupID, uint thread : SV_GroupIndex)
{
	const uint slot = group.x;
	if (slot >= MeshSlots)
		return;
	ByteAddressBuffer meshes = ResourceDescriptorHeap[MeshesIndex];
	const uint row = slot * kMeshRowBytes;
	const uint count = meshes.Load(row + 24);
	const uint first = meshes.Load(row + 32);
	// The range starts at an even index and holds an even count, so an odd mesh's last word fills the range's own padding.
	// A row without a range gets no words, and no early exit tests the count: past `if (count == 0 || ...) return;` AMD's RDNA2 compiler
	// reads the count as 0, which leaves the arena empty and all grass undrawn (docs/development/shader-rules.md).
	const uint words = first != kNoIndices ? (count + 1) / 2 : 0u;
	const DeviceRef source = meshes.Load2(row + 8);
	RWByteAddressBuffer arena = ResourceDescriptorHeap[ArenaIndex];
	[loop] for (uint word = thread; word < words; word += 64)
		arena.Store(first * 2 + word * 4, DeviceLoad(uint, DeviceRefAdd(source, word * 4)));
}
