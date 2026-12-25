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
	uint FirstGlow;  // Where the colors of its glow map go, 0 without one
	uint Effect;     // It only adds light. What follows is for those alone
	uint UseTextureAlpha;
	uint UsePaletteColor;
	uint UsePaletteAlpha;
	float PaletteRow;       // What of its place in the palette's height is the material's: for the color
	float PaletteAlphaRow;  // And for the alpha
	uint PointCount;        // Of a billboard, whose planes all have the mean light of its own mesh. 0 for others
	uint BakePad;
	float4 PointPlaces[16];  // Over that mesh, in the texture. z: how much of it a point stands for, along one side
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
Texture2D<float4> GlowMap : register(t2);  // Of an effect its palette
#endif
RWStructuredBuffer<uint> Colors : register(u0);
SamplerState LinearWrapSampler : register(s0);

float2 VertexUV(BakeVertex vertex)
{
	float2 uv = f16tof32(uint2(vertex.uv & 0xFFFF, vertex.uv >> 16));
	return abs(uv) < 65504.0 ? uv : 0.0;
}

#endif  // __RTGI_BAKE_HLSLI__
