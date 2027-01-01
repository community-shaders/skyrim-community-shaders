// Drawcall Limit Fix. The capture's object picture draws every sequence of the Z-prepass by itself, so that a pixel can name its
// draw. This gives each sequence slot indirect arguments of its own, with no indices for a slot that BuildDraws did not fill.

// Must match PictureConstants in ObjectPicture.cpp.
cbuffer PictureConstants : register(b0)
{
	uint SequencesIndex;  // RWByteAddressBuffer's SRV: DrawSequence[]
	uint CountsIndex;     // the buckets' draw counts
	uint ArgumentsIndex;  // RWByteAddressBuffer: per slot the instance word, then the indexed draw's five
	uint First;           // the range's first slot
	uint Capacity;        // its slots
	uint CountWord;       // its count's word, kNoDraws to write the slots as empty
}

static const uint kNoDraws = 0xFFFFFFFF;    // Mirrors kNoDraws
static const uint kSequenceBytes = 112;     // Mirrors sizeof(DrawSequence)
static const uint kSequenceArguments = 88;  // Mirrors offsetof(DrawSequence, indexCount) - 4. The instance word, with the draw's arguments after it
static const uint kArgumentBytes = 24;      // Mirrors kArgumentBytes

[numthreads(64, 1, 1)] void main(uint index : SV_DispatchThreadID) {
	if (index >= Capacity)
		return;
	ByteAddressBuffer sequences = ResourceDescriptorHeap[SequencesIndex];
	ByteAddressBuffer counts = ResourceDescriptorHeap[CountsIndex];
	RWByteAddressBuffer arguments = ResourceDescriptorHeap[ArgumentsIndex];
	const uint slot = First + index;
	uint3 head = 0, tail = 0;
	if (CountWord != kNoDraws && index < counts.Load(CountWord * 4)) {
		head = sequences.Load3(slot * kSequenceBytes + kSequenceArguments);
		tail = sequences.Load3(slot * kSequenceBytes + kSequenceArguments + 12);
	}
	arguments.Store3(slot * kArgumentBytes, head);
	arguments.Store3(slot * kArgumentBytes + 12, tail);
}
