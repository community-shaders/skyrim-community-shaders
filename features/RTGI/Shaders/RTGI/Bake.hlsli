#ifndef __RTGI_BAKE_HLSLI__
#define __RTGI_BAKE_HLSLI__

// What the bakes know of a mesh and its material
cbuffer BakeCB : register(b0)
{
	uint FirstVertex;
	uint FirstColor;
	uint VertexCount;
	uint TextureCount;
	uint UseVertexColor;
	uint UseVertexAlpha;
	float UVDensity;  // Texture coordinate length across a mean triangle
	uint AlphaTested;
	uint FirstTriangle;
	uint TriangleCount;
	float AlphaThreshold;
	uint pad0;
};

struct BakeVertex
{
	uint uv;
	uint color;
	uint2 landWeights;
};

StructuredBuffer<BakeVertex> Vertices : register(t0);
#if defined(LANDSCAPE)
Texture2D<float4> Diffuse[6] : register(t1);
#else
Texture2D<float4> Diffuse[1] : register(t1);
#endif
RWStructuredBuffer<uint> Colors : register(u0);
SamplerState LinearWrapSampler : register(s0);

float2 VertexUV(BakeVertex vertex)
{
	float2 uv = f16tof32(uint2(vertex.uv & 0xFFFF, vertex.uv >> 16));
	return abs(uv) < 65504.0 ? uv : 0.0;
}

#endif  // __RTGI_BAKE_HLSLI__
