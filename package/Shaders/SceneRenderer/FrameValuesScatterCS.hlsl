// Copies the frame values' staged rows into the scene set's frame value buffers, in place. This batch waits for the frame wait, which the
// frame's upload job signals once it has written the frame's slice of the staging buffer.
// Only the frame's first committed run copies: every other run's latch is zeroed (FrameValues::LatchScatter).
//
// Must match FrameValuesScatter.h and FrameValuesScatter.cpp's Constants.
#include "Common/DeviceRef.hlsli"

cbuffer FrameValuesScatterConstants : register(b0)
{
	uint LatchIndex;   // ByteAddressBuffer, the scatter's latch block
	uint LatchOffset;  // this run's region: the staging buffer's view, then the slice's offset
	uint2 Padding;
}

// Header: chunk count, the chunk table's byte in the buffer, the target count, a word of padding, then one DeviceRef per target
// (FrameValueBuffer order).
static const uint kHeaderTargets = 16;  // Mirrors sizeof(FrameValuesScatter::Header)
// Chunks: { target, dstByte, srcByte, bytes }, each at most kChunkBytes. srcByte counts from the buffer's start.
static const uint kChunkStride = 16;  // Mirrors sizeof(FrameValuesScatter::Chunk)
static const uint kGroups = 256;      // Mirrors FrameValuesScatter::kGroups
static const uint kThreads = 64;

[numthreads(64, 1, 1)] void main(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID) {
	ByteAddressBuffer latch = ResourceDescriptorHeap[LatchIndex];
	const uint2 headerAt = latch.Load2(LatchOffset);
	if (headerAt.x == 0)
		return;  // another run of the frame copies, or nothing was kicked
	ByteAddressBuffer staging = ResourceDescriptorHeap[headerAt.x];
	const uint2 table = staging.Load2(headerAt.y);
	[loop] for (uint c = group.x; c < table.x; c += kGroups)
	{
		const uint4 chunk = staging.Load4(table.y + c * kChunkStride);
		const DeviceRef target = staging.Load2(headerAt.y + kHeaderTargets + chunk.x * 8);
		[loop] for (uint at = thread.x * 16; at < chunk.w; at += kThreads * 16)
			DeviceStore(uint4, DeviceRefAdd(target, chunk.y + at), staging.Load4(chunk.z + at), 16);
	}
}
