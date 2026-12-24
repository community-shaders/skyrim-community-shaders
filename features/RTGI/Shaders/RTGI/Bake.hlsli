#ifndef __RTGI_BAKE_HLSLI__
#define __RTGI_BAKE_HLSLI__

#include "Common/ColorManagement.hlsli"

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
	uint Glow;             // It is an effect that only adds light
	uint UseTextureAlpha;  // This and what follows is for those alone
	uint UsePaletteColor;
	uint UsePaletteAlpha;
	float PaletteRow;       // What of its place in the palette's height is the material's: for the colour
	float PaletteAlphaRow;  // And for the alpha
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
Texture2D<float4> Palette : register(t8);
RWStructuredBuffer<uint> Colors : register(u0);
SamplerState LinearWrapSampler : register(s0);
SamplerState LinearClampSampler : register(s1);

float2 VertexUV(BakeVertex vertex)
{
	float2 uv = f16tof32(uint2(vertex.uv & 0xFFFF, vertex.uv >> 16));
	return abs(uv) < 65504.0 ? uv : 0.0;
}

// The light an effect's texel adds, linear. A palette is looked up by the texture across and the vertex down
float3 GlowLight(float4 texel, float4 vertexColor)
{
	float3 color = UsePaletteColor ? Palette.SampleLevel(LinearClampSampler, float2(texel.g, PaletteRow * vertexColor.r), 0).rgb : texel.rgb;
	float alpha = vertexColor.a * (UseTextureAlpha ? texel.a : 1.0);
	if (UsePaletteAlpha)
		alpha = Palette.SampleLevel(LinearClampSampler, float2(texel.a, PaletteAlphaRow * vertexColor.a), 0).a;
	return ColorManagement::SceneToLinear(ColorManagement::TextureToWorking(color) * alpha);
}

#endif  // __RTGI_BAKE_HLSLI__
