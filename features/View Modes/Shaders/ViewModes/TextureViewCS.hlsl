// Shows one texture full screen for a ViewMode::Kind::Texture definition: picks its channels,
// maps rangeMin..rangeMax to the display range, and colours one channel through Turbo for heatmaps.

#include "ViewModes/ScreenPass.hlsli"

Texture2D<float4> Source : register(t1);
SamplerState LinearSampler : register(s0);

// Mirrors ViewModes::TextureCB in src/Features/ViewModes.h and the ViewMode::Channels / Encoding enums.
cbuffer TextureParams : register(b1)
{
	uint Channels;  // 0 RGB, 1 R, 2 G, 3 B, 4 A
	uint Encoding;  // 0 Color, 1 Heatmap
	float RangeMin;
	float RangeMax;
	float2 UvMax;
	uint Invert;
	float pad0;
};

[numthreads(8, 8, 1)] void main(uint3 dispatchID : SV_DispatchThreadID) {
	if (any(dispatchID.xy >= ViewModes::RenderSize))
		return;

	const float2 uv = (dispatchID.xy + 0.5) / ViewModes::RenderSize;
	const float4 value = Source.SampleLevel(LinearSampler, uv * UvMax, 0);

	float3 rgb = Channels == 0 ? value.rgb : value[Channels - 1].xxx;
	rgb = (rgb - RangeMin) / max(RangeMax - RangeMin, 1e-6);
	if (Invert)
		rgb = 1.0 - rgb;

	const float3 color = Encoding == 1 ? ViewModes::Turbo(rgb.x) : saturate(rgb);
	ViewModes::Write(dispatchID.xy, color);
}
