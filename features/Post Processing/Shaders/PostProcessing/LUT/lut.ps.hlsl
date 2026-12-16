// LUT application: purely per-pixel lookup. SV_Position at pixel centers is
// tid + 0.5.

#include "PostProcessing/fullscreen.hlsli"

#include "Common/Color.hlsli"

Texture2D<float3> TexColor : register(t0);
Texture2D<float3> TexLut : register(t1);
Texture3D<float3> TexLut3D : register(t2);
// Scene LUTs: 2D in t3-t6, 3D in t7-t10
Texture2D<float3> TexSlot0 : register(t3);
Texture2D<float3> TexSlot1 : register(t4);
Texture2D<float3> TexSlot2 : register(t5);
Texture2D<float3> TexSlot3 : register(t6);
Texture3D<float3> TexSlot3D0 : register(t7);
Texture3D<float3> TexSlot3D1 : register(t8);
Texture3D<float3> TexSlot3D2 : register(t9);
Texture3D<float3> TexSlot3D3 : register(t10);

cbuffer LUTCB : register(b1)
{
	float3 InputMin : packoffset(c0.x);
	float Strength : packoffset(c0.w);
	float3 InputMax : packoffset(c1.x);
	int LutType : packoffset(c1.w);
	float4 SlotWeights : packoffset(c2);
	int4 SlotTypes : packoffset(c3);
	float BaseWeight : packoffset(c4.x);
};

// x -> y -> z
float3 biLerp(in float3 values[8], in float3 lerpFactors)
{
	float3 x1 = lerp(values[0], values[1], lerpFactors.x);
	float3 x2 = lerp(values[2], values[3], lerpFactors.x);
	float3 x3 = lerp(values[4], values[5], lerpFactors.x);
	float3 x4 = lerp(values[6], values[7], lerpFactors.x);
	float3 y1 = lerp(x1, x2, lerpFactors.y);
	float3 y2 = lerp(x3, x4, lerpFactors.y);
	float3 z = lerp(y1, y2, lerpFactors.z);
	return z;
}

float3 ApplyLut1D(float3 color, bool perChannel, Texture2D<float3> lut, uint width)
{
	[branch] if (!perChannel)
	{
		float luma = Color::RGBToLuminance(color);
		float pxCoord = saturate((luma - InputMin.x) / (InputMax.x - InputMin.x)) * (width - 1);
		int px0 = clamp(int(pxCoord), 0, width - 1);
		int px1 = min(px0 + 1, width - 1);
		float targetLuma = lerp(lut[int2(px0, 0)].x, lut[int2(px1, 0)].x, saturate(pxCoord - px0));
		color *= targetLuma / (luma + 1e-8);
	}
	else
	{
		float3 pxCoord = saturate((color - InputMin) / (InputMax - InputMin)) * (width - 1);
		int3 px0 = clamp(int3(pxCoord), 0, width - 1);
		int3 px1 = min(px0 + 1, width - 1);
		float3 lerpFactors = saturate(pxCoord - px0);
		color.r = lerp(lut[int2(px0.x, 0)].x, lut[int2(px1.x, 0)].x, lerpFactors.x);
		color.g = lerp(lut[int2(px0.y, 0)].y, lut[int2(px1.y, 0)].y, lerpFactors.y);
		color.b = lerp(lut[int2(px0.z, 0)].z, lut[int2(px1.z, 0)].z, lerpFactors.z);
	}
	return color;
}

float3 ApplyLut3D(float3 color, bool strip, Texture2D<float3> lut, Texture3D<float3> lut3D, uint3 dims)
{
	dims = strip ? uint3(dims.y, dims.y, dims.x / dims.y) : dims;

	float3 pxCoord = saturate((color - InputMin) / (InputMax - InputMin)) * (dims - 1);
	int3 px0 = clamp(int3(pxCoord), 0, dims - 1);
	int3 px1 = min(px0 + 1, dims - 1);
	float3 lerpFactors = saturate(pxCoord - px0);

	float3 lutSamples[8];
	[branch] if (strip)
	{
		lutSamples[0] = lut[int2(px0.x + dims.y * px0.z, px0.y)];
		lutSamples[1] = lut[int2(px1.x + dims.y * px0.z, px0.y)];
		lutSamples[2] = lut[int2(px0.x + dims.y * px0.z, px1.y)];
		lutSamples[3] = lut[int2(px1.x + dims.y * px0.z, px1.y)];
		lutSamples[4] = lut[int2(px0.x + dims.y * px1.z, px0.y)];
		lutSamples[5] = lut[int2(px1.x + dims.y * px1.z, px0.y)];
		lutSamples[6] = lut[int2(px0.x + dims.y * px1.z, px1.y)];
		lutSamples[7] = lut[int2(px1.x + dims.y * px1.z, px1.y)];
	}
	else
	{
		lutSamples[0] = lut3D[px0];
		lutSamples[1] = lut3D[int3(px1.x, px0.y, px0.z)];
		lutSamples[2] = lut3D[int3(px0.x, px1.y, px0.z)];
		lutSamples[3] = lut3D[int3(px1.x, px1.y, px0.z)];
		lutSamples[4] = lut3D[int3(px0.x, px0.y, px1.z)];
		lutSamples[5] = lut3D[int3(px1.x, px0.y, px1.z)];
		lutSamples[6] = lut3D[int3(px0.x, px1.y, px1.z)];
		lutSamples[7] = lut3D[px1];
	}

	return biLerp(lutSamples, lerpFactors);
}

// type: 0 - 1d luma, 1 - 1d per channel, 2 - 3d in 2d, 3 - 3d
float3 ApplyLut(float3 color, int type, Texture2D<float3> lut, Texture3D<float3> lut3D)
{
	uint3 dims = 1;
	[branch] if (type == 3)
		lut3D.GetDimensions(dims.x, dims.y, dims.z);
	else lut.GetDimensions(dims.x, dims.y);

	float3 result;
	[branch] if (type <= 1)
		result = ApplyLut1D(color, type == 1, lut, dims.x);
	else result = ApplyLut3D(color, type == 2, lut, lut3D, dims);
	return result;
}

float4 main(FullscreenTriangleVSOutput input) : SV_Target
{
	uint2 tid = uint2(input.Position.xy);

	const float3 original = TexColor[tid].rgb;

	// Scene LUTs take their weights; the base LUT, or the ungraded image without one, takes the rest.
	float3 color = BaseWeight * original;
	[branch] if (LutType >= 0 && BaseWeight > 0)
		color = BaseWeight * ApplyLut(original, LutType, TexLut, TexLut3D);
	[branch] if (SlotTypes.x >= 0)
		color += SlotWeights.x * ApplyLut(original, SlotTypes.x, TexSlot0, TexSlot3D0);
	[branch] if (SlotTypes.y >= 0)
		color += SlotWeights.y * ApplyLut(original, SlotTypes.y, TexSlot1, TexSlot3D1);
	[branch] if (SlotTypes.z >= 0)
		color += SlotWeights.z * ApplyLut(original, SlotTypes.z, TexSlot2, TexSlot3D2);
	[branch] if (SlotTypes.w >= 0)
		color += SlotWeights.w * ApplyLut(original, SlotTypes.w, TexSlot3, TexSlot3D3);

	color = lerp(original, color, saturate(Strength));

	return float4(color, 1);
}
