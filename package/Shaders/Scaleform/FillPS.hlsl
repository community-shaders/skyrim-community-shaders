// Scaleform GFx 3.3's fill pixel shaders (GRendererD3D1x, the game's first pixel shader table).
//
// PS_KIND, the game renderer's pixel shader index (its member +0x240 + 8 * index):
//    1 solid colour                     2 bitmap (cxform x texture)           3 bitmap, multiply
//    4 glyph alpha (colour, texture a)  5 bitmap of DrawBitmaps (cxform x tex) 6 the same, multiply
//    7-10 video in YUV and YUVA (not built: no YUV texture is ever made)
//   11 gouraud (colour, factor alpha)  12 gouraud without factors            13 gouraud and one texture
//   14 gouraud and two textures        15-18: 11-14, multiply
// The renderer picks the multiply variants for the Multiply and Darken blend modes.

#ifndef PS_KIND
#	define PS_KIND 1
#endif

#include "Scaleform/Fill.hlsli"
static float4 cxmul = FillRecord.cxmul;
static float4 cxadd = FillRecord.cxadd;
static Texture2D tex0 = ResourceDescriptorHeap[Texture0Index];
static Texture2D tex1 = ResourceDescriptorHeap[Texture1Index];
static SamplerState samp = SamplerDescriptorHeap[Sampler0Index];

float4 FillColor(float4 color, float4 factor, float2 tc0, float2 tc1)
{
#if PS_KIND == 1
	color = cxmul;  // the solid fill's constant
#else
#	if PS_KIND == 2 || PS_KIND == 3 || PS_KIND == 5 || PS_KIND == 6
	color = tex0.Sample(samp, tc0);
#	elif PS_KIND == 13 || PS_KIND == 17
	color = lerp(color, tex0.Sample(samp, tc0), factor.b);
#	elif PS_KIND == 14 || PS_KIND == 18
	color = lerp(tex1.Sample(samp, tc1), tex0.Sample(samp, tc0), factor.b);
#	endif
	color = color * cxmul + cxadd;
#	if PS_KIND == 4
	color.a = color.a * tex0.Sample(samp, tc0).a;
#	elif PS_KIND == 11 || PS_KIND == 13 || PS_KIND == 15 || PS_KIND == 17
	color.a = color.a * factor.a;
#	endif
#endif
#if PS_KIND == 3 || PS_KIND == 6 || PS_KIND >= 15
	color = lerp(1, color, color.a);
#endif
	return color;
}

float4 main(ScaleformFillVaryings input) : SV_Target
{
	return FillColor(input.color, input.factor, input.tc0, input.tc1);
}
