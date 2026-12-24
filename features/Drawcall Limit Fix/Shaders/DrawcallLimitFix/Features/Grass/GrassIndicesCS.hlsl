// Drawcall Limit Fix. Grass's index arena. A group per mesh slot writes the mesh's R16 indices from its leased index buffer to its range
// of the arena, which the grass draws bind as their index buffer. A slot without a mesh or without a range writes nothing.
//
// The visibility pass names a pixel's triangle by a flat value from the triangle's first vertex (SV_PrimitiveID costs the vertex reuse), so
// no two triangles of a mesh may start with the same index: that index is the triangle's lead. Rotating a triangle keeps its winding, so
// each triangle takes one of its three vertices as its lead if it can. One that gets none starts with an index past the mesh's vertices,
// which stands for a copy of its first vertex. The words behind the indices tell a lead's triangle, and a copy's vertex.

#include "Common/DeviceRef.hlsli"

// Must match GrassIndicesConstants in GrassTables.h.
cbuffer GrassIndicesConstants : register(b0)
{
	uint MeshesIndex;  // ByteAddressBuffer: GrassInstances::MeshRow per mesh slot
	uint ArenaIndex;   // RWByteAddressBuffer: the arena's 16-bit indices
	uint MeshSlots;    // the slots the dispatch covers
	uint DrawsIndex;   // RWByteAddressBuffer: the draws buffer, whose header counts the copies
}

// GrassLayout.h, MeshRow: the index ref at 8, the index count at 24, the first index at 32, the vertex count at 36.
static const uint kMeshRowBytes = 48;
static const uint kNoIndices = 0xFFFFFFFFu;
static const uint kStatCopies = 52;  // DrawsHeader
static const uint kThreads = 64;

groupshared uint Copies;

// Triangle a_triangle's three R16 indices, in the two words that hold them.
uint3 SourceTriangle(DeviceRef a_source, uint a_triangle, uint a_vertices)
{
	const uint first = 3 * a_triangle;
	const uint low = DeviceLoad(uint, DeviceRefAdd(a_source, (first >> 1) * 4));
	const uint high = DeviceLoad(uint, DeviceRefAdd(a_source, (first >> 1) * 4 + 4));
	const uint3 corners = (first & 1) != 0 ? uint3(low >> 16, high & 0xFFFFu, high >> 16) : uint3(low & 0xFFFFu, low >> 16, high & 0xFFFFu);
	return min(corners, a_vertices - 1);  // a broken mesh must not write to another's range
}

[numthreads(kThreads, 1, 1)] void main(uint3 group : SV_GroupID, uint thread : SV_GroupIndex)
{
	const uint slot = group.x;
	ByteAddressBuffer meshes = ResourceDescriptorHeap[MeshesIndex];
	const uint row = slot * kMeshRowBytes;
	const uint count = meshes.Load(row + 24);
	const uint first = meshes.Load(row + 32);
	const uint vertices = meshes.Load(row + 36);
	// A row without a range gets no triangles, and no early exit tests the count: past `if (count == 0 || ...) return;` AMD's RDNA2 compiler
	// reads the count as 0, which leaves the arena empty and all grass undrawn (docs/development/shader-rules.md).
	const uint triangles = first != kNoIndices ? count / 3 : 0u;
	const uint leads = first != kNoIndices ? vertices + triangles : 0u;
	const uint indexBytes = first * 2;
	const uint leadBytes = (first + ((count + 1) & ~1u)) * 2;
	const DeviceRef source = meshes.Load2(row + 8);
	globallycoherent RWByteAddressBuffer arena = ResourceDescriptorHeap[ArenaIndex];

	if (thread == 0)
		Copies = 0;
	uint lead, triangle_, round;
	[loop] for (lead = thread; lead < leads; lead += kThreads)
		arena.Store(leadBytes + lead * 4, 0xFFFFFFFFu);
	AllMemoryBarrierWithGroupSync();

	// Each round, the triangles without a lead ask for their next vertex. The word is the round over the triangle, so the smallest keeps a
	// vertex with the triangle that took it in an earlier round, and gives a free one to one triangle of this round's.
	[loop] for (round = 0; round < 3; ++round)
	{
		[loop] for (triangle_ = thread; triangle_ < triangles; triangle_ += kThreads)
		{
			const uint3 corners = SourceTriangle(source, triangle_, vertices);
			bool led = false;
			[loop] for (uint earlier = 0; earlier < round; ++earlier)
				led = led || arena.Load(leadBytes + corners[earlier] * 4) == ((earlier << 16) | triangle_);
			if (!led) {
				uint previous;
				arena.InterlockedMin(leadBytes + corners[round] * 4, (round << 16) | triangle_, previous);
			}
		}
		AllMemoryBarrierWithGroupSync();
	}

	// Two triangles fill three words, so a thread writes them in pairs. The last word of an odd mesh's pair is not in its range.
	[loop] for (uint pair = thread; pair * 2 < triangles; pair += kThreads)
	{
		uint3 rotated[2] = { uint3(0, 0, 0), uint3(0, 0, 0) };
		[loop] for (uint half_ = 0; half_ < 2; ++half_)
		{
			triangle_ = pair * 2 + half_;
			if (triangle_ >= triangles)
				break;
			const uint3 corners = SourceTriangle(source, triangle_, vertices);
			if (arena.Load(leadBytes + corners.x * 4) == triangle_)
				rotated[half_] = corners;
			else if (arena.Load(leadBytes + corners.y * 4) == ((1u << 16) | triangle_))
				rotated[half_] = corners.yzx;
			else if (arena.Load(leadBytes + corners.z * 4) == ((2u << 16) | triangle_))
				rotated[half_] = corners.zxy;
			else
			{
				uint copy;
				InterlockedAdd(Copies, 1, copy);
				arena.Store(leadBytes + (vertices + copy) * 4, (corners.x << 16) | triangle_);
				rotated[half_] = uint3(vertices + copy, corners.yz);
			}
		}
		const uint3 a = rotated[0], b = rotated[1];
		const uint at = indexBytes + pair * 12;
		arena.Store2(at, uint2(a.x | (a.y << 16), a.z | (b.x << 16)));
		if (pair * 2 + 1 < triangles)
			arena.Store(at + 8, b.y | (b.z << 16));
	}
	AllMemoryBarrierWithGroupSync();
	if (thread == 0 && Copies != 0) {
		RWByteAddressBuffer draws = ResourceDescriptorHeap[DrawsIndex];
		uint before;
		draws.InterlockedAdd(kStatCopies, Copies, before);
	}
}
