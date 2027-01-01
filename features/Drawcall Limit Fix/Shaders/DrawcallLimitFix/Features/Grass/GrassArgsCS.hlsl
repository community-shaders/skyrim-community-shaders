// Packs one draw per non-empty draw slot (bucket * 3 + tier) into the draws buffer, counted for ExecuteIndirect. The vertex offset carries the
// slot above the 16 bits of a mesh's vertex (RunGrass.hlsl reads it back).
// Mode 1 packs phase 1's depth draws and mode 2 phase 2's. Each packed draw also counts for its bucket's colour program, whose resolve only asks
// whether there are any.
// A count is clamped to the bucket's range, as GrassCullCS's Append stores nothing past it. firstInstance is the start of the draw's visible
// range. D3D12's SV_InstanceID does not count from it, so the word before the arguments goes into the push data.

#include "DrawcallLimitFix/Features/Grass/GrassLayout.hlsli"

// Must match GrassArgsConstants in GrassTables.h.
cbuffer GrassArgsConstants : register(b0)
{
	uint DrawIndex;     // ByteAddressBuffer, GrassInstances::DrawRow, whose bucketSlots bounds the slots
	uint BucketsIndex;  // ByteAddressBuffer: GrassInstances::BucketRow per bucket slot
	uint MeshesIndex;   // ByteAddressBuffer: GrassInstances::MeshRow per mesh slot
	uint DrawsIndex;    // RWByteAddressBuffer: the draws buffer
	uint Mode;          // 1 or 2
	uint DrawSlots;     // the slots the dispatch covers, buckets times 3
	uint Padding0;
	uint Padding1;
}

void Pack(RWByteAddressBuffer a_draws, uint a_counter, uint a_array, uint a_program, MeshRow a_mesh, uint a_slot, uint a_instances, uint a_first)
{
	uint at, before;
	a_draws.InterlockedAdd(a_counter, 1u, at);
	a_draws.InterlockedAdd(kColourDraws + a_program * 4, 1u, before);
	const uint record = a_array + at * sizeof(DrawArgs);
	DrawArgs args;
	args.instanceWord = a_first;
	args.indexCount = a_mesh.indexCount;
	args.instanceCount = a_instances;
	args.firstIndex = a_mesh.firstIndex;
	args.vertexOffset = int(a_slot << 16);
	args.firstInstance = a_first;
	a_draws.Store<DrawArgs>(record, args);
}

[numthreads(64, 1, 1)] void main(uint a_id : SV_DispatchThreadID) {
	ByteAddressBuffer draw = ResourceDescriptorHeap[DrawIndex];
	RWByteAddressBuffer draws = ResourceDescriptorHeap[DrawsIndex];
	if (a_id >= DrawSlots || a_id >= kMaxDrawSlots)
		return;
	const uint bucket = a_id / kTiers;
	const uint tier = a_id % kTiers;
	if (bucket >= draw.Load<DrawRow>(0).bucketSlots)
		return;
	ByteAddressBuffer buckets = ResourceDescriptorHeap[BucketsIndex];
	const uint bucketAt = bucket * sizeof(BucketEntry);
	const BucketRow row = buckets.Load<BucketRow>(bucketAt);
	const uint mesh = buckets.Load(bucketAt + kBucketMesh + tier * 4);
	if (min(row.instanceCount, mesh ^ kNoMesh) == 0u)
		return;
	const uint count = min(draws.Load(kCountsOffset + a_id * 4), row.instanceCount);
	ByteAddressBuffer meshes = ResourceDescriptorHeap[MeshesIndex];
	const MeshRow indices = meshes.Load<MeshRow>(mesh * sizeof(MeshRow));
	if (indices.firstIndex == kNoIndices)
		return;
	// As GrassCullCS's Append fills them.
	const uint base = buckets.Load(bucketAt + kBucketVisibleBase + tier * 4);
	const uint first = tier == 2 ? base - count : base;
	const uint program = (row.flags & kBucketTruePbr) != 0 ? 1u : 0u;
	if (Mode == 1) {
		draws.Store(kPhaseOneCountsOffset + a_id * 4, count);
		if (count)
			Pack(draws, kPhaseOneDraws, kPhaseOneArgs, program, indices, a_id, count, first);
	} else {
		const uint phaseOne = draws.Load(kPhaseOneCountsOffset + a_id * 4);
		if (count > phaseOne)
			Pack(draws, kPhaseTwoDraws, kPhaseTwoArgs, program, indices, a_id, count - phaseOne, tier == 2 ? first : first + phaseOne);
	}
}
