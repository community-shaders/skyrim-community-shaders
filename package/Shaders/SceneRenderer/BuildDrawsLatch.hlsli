#ifndef DCLF_BUILD_DRAWS_LATCH_HLSLI
#define DCLF_BUILD_DRAWS_LATCH_HLSLI

// Reads a BuildDrawsLatch in the passes that share a segment's culling values.

#include "ORGModuleServices/ViewCull.hlsli"
#include "SceneRenderer/BuildDrawsLayout.hlsli"

BuildDrawsLatch BuildDrawsLatchAt(uint a_bufferIndex, uint a_offset)
{
	ByteAddressBuffer latch = ResourceDescriptorHeap[a_bufferIndex];
	return latch.Load<BuildDrawsLatch>(a_offset);
}

float4x4 RowsMatrix(float4 a_rows[4]) { return float4x4(a_rows[0], a_rows[1], a_rows[2], a_rows[3]); }

// A sphere test. The position less the eye is one precise expression: folded into a matrix or reordered, large terms would cancel in float.
bool LatchInView(BuildDrawsLatch a_latch, float3 a_centre, float a_radius)
{
	const precise float3 fromEye = a_centre - a_latch.cullEye.xyz;
	return ViewCullSphereInFrustum(RowsMatrix(a_latch.viewProj), fromEye, a_radius, (a_latch.cullFlags & kCullNoNearPlane) != 0);
}

// Only a positive radius grows, since the test culls a zero radius whatever the planes.
float PortalRadiusWithMargin(float a_radius, float a_margin)
{
	return a_radius > 0.0f ? a_radius + a_margin : a_radius;
}

#endif  // DCLF_BUILD_DRAWS_LATCH_HLSLI
