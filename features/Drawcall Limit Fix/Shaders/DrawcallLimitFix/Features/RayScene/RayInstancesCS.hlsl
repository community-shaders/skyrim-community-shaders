// Drawcall Limit Fix. The ray scene's instances: one per object slot, from the rows this frame's depth pass draws with (RayPasses.cpp).
//
// Instance i is object slot i. A slot the ray scene does not hold, whose structure is not built yet, or that is hidden, gets no bottom
// level structure, which makes it inactive.
//
// Only the native path has ray queries, so this shader builds with DXC alone.

#include "Common/DCLFPlacement.hlsli"

// Must match InstanceConstants in RayPasses.cpp.
cbuffer InstanceConstants : register(b0)
{
	uint RowsIndex;        // StructuredBuffer<uint>, by object slot
	uint AddressesIndex;   // StructuredBuffer<uint2>, by geometry
	uint PlacementsIndex;  // StructuredBuffer<DCLFPlacement>, by object slot
	uint InstancesIndex;   // RWStructuredBuffer<Instance>
	float3 Anchor;
	uint FrameIndex;  // RWStructuredBuffer<uint>: FrameRow in RayStructures.h
	float3 InstanceAnchor;
	uint ObjectCount;
	uint Stamp;
	uint Begin;  // 1: write the frame row, 0: write the instances
	uint2 Padding;
}

// The APIs' instance layout.
struct Instance
{
	float4 Transform[3];
	uint IdAndMask;
	uint ContributionAndFlags;
	uint2 Structure;
};

static const uint kGeometryMask = 0x00FFFFFF;
static const uint kTwoSided = 1u << 31;
static const uint kCullDisable = 1u << 0;
static const uint kFrontCounterClockwise = 1u << 1;
static const uint kMaskOpaque = 0x01;
static const uint kActiveInstancesWord = 5;
static const uint kMissingInstancesWord = 6;

[numthreads(64, 1, 1)] void main(uint a_slot : SV_DispatchThreadID) {
	RWStructuredBuffer<uint> frame = ResourceDescriptorHeap[FrameIndex];
	if (Begin) {
		if (a_slot == 0) {
			frame[0] = asuint(Anchor.x);
			frame[1] = asuint(Anchor.y);
			frame[2] = asuint(Anchor.z);
			frame[3] = ObjectCount;
			frame[4] = Stamp;
			frame[kActiveInstancesWord] = 0;
			frame[kMissingInstancesWord] = 0;
		}
		return;
	}
	if (a_slot >= ObjectCount)
		return;
	StructuredBuffer<uint> rows = ResourceDescriptorHeap[RowsIndex];
	RWStructuredBuffer<Instance> instances = ResourceDescriptorHeap[InstancesIndex];
	Instance instance = (Instance)0;
	const uint row = rows[a_slot];
	if (row & kGeometryMask) {
		StructuredBuffer<uint2> addresses = ResourceDescriptorHeap[AddressesIndex];
		StructuredBuffer<DCLFPlacement> placements = ResourceDescriptorHeap[PlacementsIndex];
		const uint2 structure = addresses[(row & kGeometryMask) - 1];
		const DCLFPlacement placement = placements[a_slot];
		const bool shown = placement.Bound.w >= 0.0f;
		if (shown && !any(structure))
			InterlockedAdd(frame[kMissingInstancesWord], 1);
		if (shown && any(structure)) {
			[unroll] for (uint i = 0; i < 3; ++i)
				instance.Transform[i] = float4(placement.World[i].xyz, placement.World[i].w - InstanceAnchor[i]);
			// Rays tell front from back in the mesh's own space, the rasterizer on the screen: a mirrored object differs.
			const bool mirrored = dot(placement.World[0].xyz, cross(placement.World[1].xyz, placement.World[2].xyz)) < 0.0f;
			const uint flags = ((row & kTwoSided) ? kCullDisable : 0) | (mirrored ? kFrontCounterClockwise : 0);
			instance.IdAndMask = kMaskOpaque << 24;
			instance.ContributionAndFlags = flags << 24;
			instance.Structure = structure;
			InterlockedAdd(frame[kActiveInstancesWord], 1);
		}
	}
	instances[a_slot] = instance;
}
