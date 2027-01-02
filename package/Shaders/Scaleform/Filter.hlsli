#ifndef __SCALEFORM_FILTER_DEPENDENCY_HLSL__
#define __SCALEFORM_FILTER_DEPENDENCY_HLSL__

// The resources of Scaleform's filter shaders. The push block must match FilterBlock in src/EnginePorts/Scaleform/Passes.cpp.

#include "Common/OrgResources.hlsli"

ORG_PUSH_BLOCK(
	uint FilterGeometryIndex;    // ByteAddressBuffer: the vertices, the matrix and the constants
	uint FilterVertexOffset;     // bytes: the rectangle's vertices, a float4 position and a float2 coordinate each
	uint FilterMatrixOffset;     // bytes: the vertex stage's float4x4
	uint FilterConstantsOffset;  // bytes: BlurConstants, or the colour matrix's constants
	uint FilterSourceIndex;      // Texture2D<float4>: t0
	uint FilterSecondIndex;      // t1
	uint FilterSampler0Index;    // SamplerState: s0
	uint FilterSampler1Index;)   // s1

static ByteAddressBuffer FilterGeometry = ResourceDescriptorHeap[FilterGeometryIndex];

struct ScaleformFilterVertex
{
	float4 mvp[4];  // the column-major float4x4's memory rows
};
static ScaleformFilterVertex FilterVertex = FilterGeometry.Load<ScaleformFilterVertex>(FilterMatrixOffset);

struct ScaleformFilterVaryings
{
	[[vk::location(0)]] float2 tc: TEXCOORD0;
	float4 vpos: SV_Position;
};

#endif
