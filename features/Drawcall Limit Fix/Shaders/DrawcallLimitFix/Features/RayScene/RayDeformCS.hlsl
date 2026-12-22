// Drawcall Limit Fix. The positions of one vertex buffer of a deformed object for the ray scene (RayBodies.cpp): the bones blended as the
// vertex stages blend them (Lighting.hlsl, Effect.hlsl), or the uploaded positions of a face. They are in the space of the object's
// placement, so its instance places them like any other mesh.
//
// Only the native path has ray queries, so this shader builds with DXC alone.

#define DCLF_PULLED_VERTICES
#define SKINNED_OBJECT_PALETTES
#define DEVICE_REF_ASSUME_UNIFORM

#include "Common/DCLFPlacement.hlsli"
#include "Common/DCLFVertexPull.hlsli"

// Must match DeformJob in RayStructures.h.
cbuffer DeformJob : register(b0)
{
	uint2 Vertices;   // refs (Common/DeviceRef.hlsli)
	uint2 Stream;     // the object's float4 positions, or null
	uint2 Positions;  // out: float3 per vertex
	uint2 Layout;
	uint Stride;
	uint VertexCount;
	uint PalettesIndex;    // StructuredBuffer<float4>
	uint BoneFirst;        // the palette's first row
	uint BoneRows;         // 0: no bones
	uint PlacementsIndex;  // StructuredBuffer<DCLFPlacement>, by object slot
	uint Slot;
	uint Padding;
	float3 Eye;  // the drawing camera's
}

static StructuredBuffer<float4> DCLFPalettes = ResourceDescriptorHeap[PalettesIndex];

#include "Common/Skinned.hlsli"

static const uint kPositionBytes = 12;
static const uint kStreamBytes = 16;

float3 Deformed(uint a_vertex)
{
	DCLFDrawVertexLayout = Layout;
	DCLFStream first = { Vertices, Stride };
	DCLFStream second = first;
	if (!DeviceRefIsNull(Stream)) {
		second.address = Stream;
		second.stride = kStreamBytes;
	}
	DCLFStreamsAt(a_vertex, first, second);
	const float4 position = float4(DCLFPullPosition(first, second).xyz, 1.0f);
	if (!BoneRows)
		return position.xyz;
	const float4 weights = DCLFPullHalf4(6, first, second);
	precise int4 indices = 765.01.xxxx * DCLFPullUnorm4(6, 8, first, second);
	// Around the eye, as the vertex stages do: the weights need not sum to one, so the blend depends on its origin.
	const float3x4 bones = Skinned::GetBoneTransformMatrixBindless(BoneFirst, BoneRows, indices, Eye, weights);
	const float3 blended = mul(bones, position);

	StructuredBuffer<DCLFPlacement> placements = ResourceDescriptorHeap[PlacementsIndex];
	const DCLFPlacement placement = placements[Slot];
	const float3 rows[3] = { placement.World[0].xyz, placement.World[1].xyz, placement.World[2].xyz };
	const float3 origin = float3(placement.World[0].w, placement.World[1].w, placement.World[2].w);
	const float3 offset = blended + (Eye - origin);
	const float3 inverse[3] = { cross(rows[1], rows[2]), cross(rows[2], rows[0]), cross(rows[0], rows[1]) };
	const float determinant = dot(rows[0], inverse[0]);
	return (inverse[0] * offset.x + inverse[1] * offset.y + inverse[2] * offset.z) / determinant;
}

[numthreads(64, 1, 1)] void main(uint a_vertex : SV_DispatchThreadID) {
	if (a_vertex >= VertexCount)
		return;
	float3 position = Deformed(a_vertex);
	// A structure may only be refit while the same triangles are valid, and one with a NaN is not. An object scaled to nothing gets here.
	if (any(isnan(position)) || any(isinf(position)))
		position = 0.0f;
	DeviceStoreUniform(uint3, DeviceRefAdd(Positions, a_vertex * kPositionBytes), asuint(position));
}
