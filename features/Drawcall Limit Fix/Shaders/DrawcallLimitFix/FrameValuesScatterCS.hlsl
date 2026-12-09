// Drawcall Limit Fix. Copies the frame values' staged rows into the scene set's frame value buffers, in place.
// The frame's upload job wrote the staging and the header before it signalled the frame wait, which this batch waits for.
// The latch names the header in the frame's first committed run. Every other run's latch is zeroed (FrameValues::LatchScatter),
// so it copies nothing.

// Must match FrameValuesScatter.h and FrameValuesScatter.cpp's Constants.
#include "Common/DeviceRef.hlsli"

cbuffer FrameValuesScatterConstants : register(b0)
{
	uint LatchIndex;   // ByteAddressBuffer, the scatter's latch block
	uint LatchOffset;  // this run's region: the header's view, then its offset
	uint2 Padding;
}

// Header: chunk count, staging view, two pad words, then one DeviceRef per target (FrameValueBuffer order).
static const uint kHeaderTargets = 16;
// Chunks: { target, dstByte, srcByte, bytes } at the staging view's start, each at most kChunkBytes.
static const uint kGroups = 256;
static const uint kThreads = 64;

[numthreads(64, 1, 1)] void main(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID)
{
	ByteAddressBuffer latch = ResourceDescriptorHeap[LatchIndex];
	const uint2 headerAt = latch.Load2(LatchOffset);
	if (headerAt.x == 0)
		return;  // another run of the frame copies, or nothing was kicked
	ByteAddressBuffer header = ResourceDescriptorHeap[headerAt.x];
	const uint2 counts = header.Load2(headerAt.y);
	// A header without staging has no chunks. The count stays 0 rather than an early return on two conditions.
	const uint chunks = counts.y != 0 ? counts.x : 0;
	ByteAddressBuffer staging = ResourceDescriptorHeap[counts.y];
	[loop] for (uint c = group.x; c < chunks; c += kGroups) {
		const uint4 chunk = staging.Load4(c * 16);
		const DeviceRef target = header.Load2(headerAt.y + kHeaderTargets + chunk.x * 8);
		[loop] for (uint at = thread.x * 16; at < chunk.w; at += kThreads * 16)
			DeviceStore(uint4, DeviceRefAdd(target, chunk.y + at), staging.Load4(chunk.z + at), 16);
	}
}
