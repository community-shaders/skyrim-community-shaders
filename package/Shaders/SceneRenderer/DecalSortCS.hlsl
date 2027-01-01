// Sorts a decal bucket. BuildDrawsCS staged each visible draw with its ordinal in the engine's order as its first instance. Each thread
// ranks one draw, O(n^2), and writes it to that rank of the sorted half. Equal ordinals, which a group never has, rank by staged slot: a
// sorted slot without a draw would stay unwritten.

// Must match DecalSortConstants in Main/FrameLayout.h.
cbuffer DecalSortConstants : register(b0)
{
	uint SequencesIndex;  // RWByteAddressBuffer: DrawSequence[], the main sequences
	uint CountIndex;      // ByteAddressBuffer, the count words
	uint StagingBase;     // the staging half's first slot, the sorted half follows Capacity slots on
	uint Capacity;        // each half's slots
	uint SequenceStride;  // bytes
	uint CountOffset;     // the count word's byte offset in CountIndex
}

static const uint kInstanceCountOffset = 96;   // Mirrors offsetof(DrawSequence, instanceCount)
static const uint kFirstInstanceOffset = 108;  // Mirrors offsetof(DrawSequence, firstInstance)
static const uint kTile = 64;                  // Mirrors kDecalSortGroup

groupshared uint sharedOrdinal[kTile];

[numthreads(64, 1, 1)] void main(uint3 dispatchID : SV_DispatchThreadID, uint3 groupID : SV_GroupID, uint3 threadID : SV_GroupThreadID) {
	ByteAddressBuffer counts = ResourceDescriptorHeap[CountIndex];
	const uint count = min(counts.Load(CountOffset), Capacity);
	if (groupID.x * kTile >= count)
		return;  // uniform for the group, so before any barrier
	RWByteAddressBuffer sequences = ResourceDescriptorHeap[SequencesIndex];
	const uint index = dispatchID.x;
	const bool staged = index < count;
	const uint source = (StagingBase + (staged ? index : 0)) * SequenceStride;
	const uint mine = sequences.Load(source + kFirstInstanceOffset);

	uint rank = 0;
	[loop] for (uint tile = 0; tile < count; tile += kTile)
	{
		const uint other = tile + threadID.x;
		if (other < count)
			sharedOrdinal[threadID.x] = sequences.Load((StagingBase + other) * SequenceStride + kFirstInstanceOffset);
		GroupMemoryBarrierWithGroupSync();
		const uint keys = min(kTile, count - tile);
		if (staged) {
			[loop] for (uint k = 0; k < keys; ++k)
				rank += (sharedOrdinal[k] < mine || (sharedOrdinal[k] == mine && tile + k < index)) ? 1u : 0u;
		}
		GroupMemoryBarrierWithGroupSync();
	}
	if (!staged)
		return;

	const uint target = (StagingBase + Capacity + rank) * SequenceStride;
	// The first instance is the rank, so the bucket's plain draw finds its sequence by its instance.
	[loop] for (uint word = 0; word + 4 <= SequenceStride; word += 4)
	{
#if defined(__spirv__) || defined(DCLF_BOUND_ROWS)
		const bool instance = word == kFirstInstanceOffset;
#else
		// On D3D12 the word before the draw's arguments carries the first instance too, unless the draw's row addresses are there.
		const bool instance = word == kFirstInstanceOffset || word == kInstanceCountOffset - 8;
#endif
		sequences.Store(target + word, instance ? rank : sequences.Load(source + word));
	}
}
