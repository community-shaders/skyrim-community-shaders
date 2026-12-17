#ifndef SOFT_GLOW_HLSLI
#define SOFT_GLOW_HLSLI

/// Lens diffusion shared by the blur chain (softglow.ps.hlsl) and the Composite pass.
/// The chain spreads Source() over the image and Composite removes the same Source()
/// from each pixel, so the light that glows is light the bright areas gave up.

#include "Common/Color.hlsli"

namespace SoftGlow
{
	// Scene luminance after exposure, where middle grey is 0.18.
	static const float kBrightStart = 0.35;   // Brights Only starts to let light through
	static const float kBrightStops = 2.0;    // and passes all of it this many stops higher
	static const float kMaxLuminance = 8.0;   // brighter light gives up no more than this

	bool3 IsFinitePositive(float3 value)
	{
		return value > 0.0 && value <= 3.402823466e+38;
	}

	float ExposedLuminance(float3 color, float exposure)
	{
		return max(Color::RGBToLuminance(color) * exposure, 1e-6);
	}

	/// Light of one scene pixel that takes part in the glow, in the units of @p sceneColor.
	/// Never exceeds the pixel, and drops NaN, infinite and negative channels.
	float3 Source(float3 sceneColor, float exposure, float brightsOnly)
	{
		float3 color = IsFinitePositive(sceneColor) ? sceneColor : 0.0;
		float luminance = ExposedLuminance(color, exposure);
		float bright = smoothstep(0.0, 1.0, log2(luminance / kBrightStart) / kBrightStops);
		return color * (lerp(1.0, bright, brightsOnly) * min(1.0, kMaxLuminance / luminance));
	}

	/// 3x3 tent over @p radius. Its weights sum to one.
	float3 SampleTent(Texture2D<float4> tex, SamplerState samp, float2 uv, float2 radius)
	{
		float3 result = 0.0;
		[unroll] for (int x = -1; x <= 1; ++x)
			[unroll] for (int y = -1; y <= 1; ++y)
				result += (1u << (!x + !y)) * 0.0625 * tex.SampleLevel(samp, uv + float2(x, y) * radius, 0).rgb;
		return result;
	}

	/// @param glow Blurred Source() at this pixel, in the units of @p sceneColor
	/// @param amount Share of the source light that is spread, 0 to 1
	/// @param lift Veil of glow laid over shadows; the only term that adds light
	float3 Apply(float3 sceneColor, float3 glow, float exposure, float amount, float brightsOnly, float lift, float3 tint)
	{
		// Tint the glow without changing its luminance.
		float3 tinted = glow * tint;
		tinted *= Color::RGBToLuminance(glow) / max(Color::RGBToLuminance(tinted), 1e-12);

		float3 source = Source(sceneColor, exposure, brightsOnly);

		// The veil is added on a square root scale, close to how the eye and the display space out
		// dark tones, so it stays even across a shadow instead of only showing beside a light.
		float3 tone = sqrt(max(sceneColor, 0.0) * exposure);
		float3 veil = lift * sqrt(tinted * exposure) * saturate(1.0 - tone);
		return sceneColor - source * amount + tinted * amount + veil * (2.0 * tone + veil) / max(exposure, 1e-12);
	}
}

#endif
