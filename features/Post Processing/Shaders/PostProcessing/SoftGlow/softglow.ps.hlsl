/// Soft Glow blur chain. PS_Source writes the light that takes part in the glow at half
/// resolution, PS_Downsample fills the smaller mips, and PS_Upsample gathers them back with
/// fixed-function blending: out = tent(next mip) * UpsampleScale + mip * blend factor.
/// Every filter here sums to one, so the chain keeps the total light it was given.

#include "PostProcessing/fullscreen.hlsli"

#include "PostProcessing/SoftGlow/softglow.hlsli"
#include "PostProcessing/common.hlsli"

Texture2D<float4> TexInput : register(t0);

#ifdef HAS_EXPOSURE
StructuredBuffer<float> TexAdaptation : register(t1);

cbuffer AutoExposureCB : register(b2)
{
	float2 AdaptationRange : packoffset(c0.z);
	float ExposureCompensation : packoffset(c1.y);
	float ExposureTarget : packoffset(c2.y);
};
#endif

cbuffer SoftGlowCB : register(b1)
{
	float BrightsOnly : packoffset(c0.x);
	float ManualExposure : packoffset(c0.y);  // used when nothing meters the scene
	float UpsampleScale : packoffset(c0.z);
};

SamplerState LinearSampler : register(s0);

float GetExposure()
{
#ifdef HAS_EXPOSURE
	return ExposureTarget * ExposureCompensation / clamp(TexAdaptation[0], AdaptationRange.x, AdaptationRange.y);
#else
	return ManualExposure;
#endif
}

float4 PS_Source(FullscreenTriangleVSOutput input) : SV_Target
{
	uint width, height;
	TexInput.GetDimensions(width, height);
	const int2 last = int2(width, height) - 1;
	const int2 corner = int2(input.Position.xy) * 2 - 1;
	const float exposure = GetExposure();

	// The source is taken from each full resolution pixel before filtering, exactly as Composite removes it.
	static const float weights[4] = { 0.125, 0.375, 0.375, 0.125 };
	float3 result = 0.0;
	[unroll] for (int y = 0; y < 4; ++y)
		[unroll] for (int x = 0; x < 4; ++x)
		{
			float3 color = PreExposure::Decode(TexInput.Load(int3(clamp(corner + int2(x, y), 0, last), 0)).rgb);
			result += weights[x] * weights[y] * SoftGlow::Source(color, exposure, BrightsOnly);
		}
	return float4(min(PreExposure::Encode(result), 65504.0), 1.0);
}

float4 PS_Downsample(FullscreenTriangleVSOutput input) : SV_Target
{
	return float4(DownsampleCOD(TexInput, LinearSampler, input.TexCoord, fwidth(input.TexCoord)).rgb, 1.0);
}

float4 PS_Upsample(FullscreenTriangleVSOutput input) : SV_Target
{
	uint width, height;
	TexInput.GetDimensions(width, height);
	return float4(SoftGlow::SampleTent(TexInput, LinearSampler, input.TexCoord, rcp(float2(width, height))) * UpsampleScale, 1.0);
}
