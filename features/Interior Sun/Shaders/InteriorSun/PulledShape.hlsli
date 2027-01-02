#ifndef __INTERIOR_SUN_PULLED_SHAPE_HLSLI__
#define __INTERIOR_SUN_PULLED_SHAPE_HLSLI__

#include "Common/DeviceRef.hlsli"

// One object drawn by its slot: its vertices from the geometry's buffers, its transform from the frame's placements, one texture for its
// alpha. Must match PulledShape in PulledShape.h. In a push struct it starts on a 16-byte row.
struct PulledShape
{
	DeviceRef VertexAddress;
	DeviceRef IndexAddress;
	uint2 VertexLayout;  // BSGraphics::VertexDesc
	uint VertexStride;
	uint FirstIndex;
	uint Placements;   // the frame's placement rows' heap index
	uint ObjectIndex;  // its row
	uint Texture;      // heap indices
	uint Sampler;
	float4 UVTransform;  // scale in xy, offset in zw
	float AlphaReference;
};

#define DCLF_PULLED_VERTICES
#include "Common/DCLFPlacement.hlsli"
#include "Common/DCLFVertexPull.hlsli"

struct PulledVertex
{
	float4 PositionMS;
	float4 World[3];  // rows, absolute
	float2 UV;
};

PulledVertex PullShape(PulledShape a_shape, uint a_vertexID)
{
	DCLFDrawVertexLayout = a_shape.VertexLayout;
	DCLFStream first = { a_shape.VertexAddress, a_shape.VertexStride };
	DCLFStream second = { DeviceRef(0, 0), 0u };
	DCLFStreamsAt(DCLFPullIndex16(a_shape.IndexAddress, a_shape.FirstIndex + a_vertexID), first, second);
	StructuredBuffer<DCLFPlacement> placements = ResourceDescriptorHeap[a_shape.Placements];

	PulledVertex vertex;
	vertex.PositionMS = float4(DCLFPullPosition(first, second).xyz, 1);
	vertex.World = placements[a_shape.ObjectIndex].World;
	vertex.UV = DCLFPullHalf2(1, first, second) * a_shape.UVTransform.xy + a_shape.UVTransform.zw;
	return vertex;
}

float SampleAlpha(PulledShape a_shape, float2 a_uv)
{
	Texture2D<float4> source = ResourceDescriptorHeap[a_shape.Texture];
	SamplerState sourceSampler = SamplerDescriptorHeap[a_shape.Sampler];
	return source.Sample(sourceSampler, a_uv).a;
}

#endif  // __INTERIOR_SUN_PULLED_SHAPE_HLSLI__
