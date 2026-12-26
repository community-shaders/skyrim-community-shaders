#ifndef __RTGI_BAKE_HLSLI__
#define __RTGI_BAKE_HLSLI__

// Constants of a mesh and its material. Mirrors BakeConstants in SceneTracker.cpp
cbuffer BakeCB : register(b0)
{
	uint FirstVertex;
	uint FirstColor;
	uint VertexCount;
	uint TextureCount;
	uint UseVertexColor;
	uint UseVertexAlpha;
	float UVDensity;  // Mean length of a triangle in texture coordinates
	uint AlphaTested;
	uint FirstTriangle;
	uint TriangleCount;
	float AlphaThreshold;
	uint FirstGlow;  // First element of the glow map's colours, 0 without one
	uint Effect;     // Additive effect. The Palette and Point constants are only for these
	uint UseTextureAlpha;
	uint UsePaletteColor;
	uint UsePaletteAlpha;
	float PaletteRow;        // Material's factor for the palette row of the colour
	float PaletteAlphaRow;   // And of the alpha
	uint PointCount;         // For billboards: sample points on the original mesh, whose mean light all planes get. 0 for others
	uint Tint;               // Colour, and in the top 8 bits 1 for hair and 2 for skin
	float4 PointPlaces[16];  // Texture coordinates of the points. z: side of the square a point represents
	float4 PointTints[16];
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
Texture2D<float4> GlowMap : register(t2);  // The palette for effects
#endif
RWStructuredBuffer<uint> Colors : register(u0);
SamplerState LinearWrapSampler : register(s0);

float2 VertexUV(BakeVertex vertex)
{
	float2 uv = f16tof32(uint2(vertex.uv & 0xFFFF, vertex.uv >> 16));
	return abs(uv) < 65504.0 ? uv : 0.0;
}

#endif  // __RTGI_BAKE_HLSLI__
