/// By ProfJack/五脚猫, 2024-2-28 UTC
/// ref:
/// http://www.iryoku.com/next-generation-post-processing-in-call-of-duty-advanced-warfare
///
/// Fullscreen-triangle bloom chain. Each mip pass renders into its target mip
/// with a viewport sized to that mip. The upsample passes add up by
/// fixed-function blending: the shader returns CurrentMipMult in alpha, and the
/// blend multiplies the target by source alpha (alpha is not written).

// The push block holds the shared constants' handles, so it comes before the headers that declare them.
#define ORG_SHARED_CONSTANTS
#include "Common/OrgResources.hlsli"

struct BloomConstants
{
	// threshold
	float Threshold;
	// upsample
	float UpsampleRadius;
	float UpsampleMult;
	float CurrentMipMult;
};

#define BLOOM_RESOURCES(X)                   \
	X(SHARED, ConstantBuffer, Shared, 0)     \
	X(SRV, Texture2D<float4>, TexColor, 0)   \
	X(SRV, Texture2D<float4>, TexBloomIn, 1) \
	X(SAMPLER, SamplerState, SampColor, 0)   \
	X(LATCH, BloomConstants, Bloom, 1)
ORG_PUSH_BLOCK(BLOOM_RESOURCES(ORG_HANDLE))

#include "PostProcessing/common.hlsli"
#include "PostProcessing/fullscreen.hlsli"

BLOOM_RESOURCES(ORG_RESOURCE)

bool3 IsNaN(float3 x)
{
	return !or (or (x < 0.f, x > 0.f), x == 0.f);
}

float3 Sanitise(float3 v)
{
	bool3 err = or (IsNaN(v), (v < 0));
	v.x = err.x ? 0 : v.x;
	v.y = err.y ? 0 : v.y;
	v.z = err.z ? 0 : v.z;
	return v;
}

float3 ThresholdColor(float3 col, float threshold)
{
	float luma = Color::RGBToLuminance(col);
	if (luma < PreExposure::Encode(1e-3))
		return 0;
	return col * (max(0, luma - threshold) / luma);
}

float4 UpsampleCOD(Texture2D tex, float2 uv, float2 radius)
{
	float4 retval = 0;
	for (int x = -1; x <= 1; ++x)
		for (int y = -1; y <= 1; ++y)
			retval += (1 << (!x + !y)) * 0.0625 * tex.SampleLevel(SampColor, uv + float2(x, y) * radius, 0);
	return retval;
}

float4 PS_Threshold(FullscreenTriangleVSOutput input) : SV_Target
{
	uint2 tid = uint2(input.Position.xy);

	float3 col_input = TexColor[tid].rgb;

	float3 col = col_input;
	col = Sanitise(col);
	col = ThresholdColor(col, PreExposure::Encode(Bloom.Threshold));
	return float4(col, 1);
};

float4 PS_Downsample(FullscreenTriangleVSOutput input) : SV_Target
{
	float2 px_size = fwidth(input.TexCoord);
	float2 uv = input.TexCoord;

#ifdef FIRST_MIP
	float3 col = DownsampleCODFirstMip(TexBloomIn, SampColor, uv, px_size).rgb;
#else
	float3 col = DownsampleCOD(TexBloomIn, SampColor, uv, px_size).rgb;
#endif
	return float4(col, 1);
};

/// Upsample-accumulate pass:
///     out = dst * CurrentMipMult + UpsampleCOD(TexBloomIn) * UpsampleMult
/// The PS returns the scaled upsample contribution; the destination multiply
/// happens in the blend stage (see file header).
float4 PS_Upsample(FullscreenTriangleVSOutput input) : SV_Target
{
	float2 px_size = fwidth(input.TexCoord);
	float2 uv = input.TexCoord;

	float3 col = UpsampleCOD(TexBloomIn, uv, px_size * Bloom.UpsampleRadius).rgb * Bloom.UpsampleMult;
	return float4(col, Bloom.CurrentMipMult);
};
