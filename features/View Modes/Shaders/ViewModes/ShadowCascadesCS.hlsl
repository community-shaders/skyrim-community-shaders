// View Modes' Shadow Cascades: colours each surface by the sun shadow cascade that covers it,
// with a line where the cascade changes. Selection mirrors the engine's shadow mask pass
// (Utility.hlsl, RENDER_SHADOWMASK): by view depth against the sun light's split distances.

#include "ViewModes/ScreenPass.hlsli"

// Mirrors ViewModes::CascadeCB.
cbuffer CascadeParams : register(b1)
{
	float4 EndSplitDistances;    // xyz: where cascades 0..2 end
	float4 StartSplitDistances;  // y: where cascade 1 starts, so x..y of it blends with cascade 0
	uint CascadeCount;
	float3 pad0;
};

static const uint kNoShadow = 3;

// Mirror the cascade colours in ViewModes.cpp's Shadow Cascades legend.
static const float3 CascadeColors[4] = {
	float3(0.20, 0.55, 1.00),  // cascade 0
	float3(0.25, 0.85, 0.35),  // cascade 1
	float3(1.00, 0.70, 0.15),  // cascade 2
	float3(0.85, 0.15, 0.15),  // past the last cascade: no sun shadow
};

uint GetCascade(float a_viewDepth)
{
	const float lastEnd = CascadeCount >= 3 ? EndSplitDistances.z : CascadeCount == 2 ? EndSplitDistances.y :
	                                                                                    EndSplitDistances.x;
	if (a_viewDepth > lastEnd)
		return kNoShadow;
	if (CascadeCount >= 3 && a_viewDepth > EndSplitDistances.y)
		return 2;
	if (CascadeCount >= 2 && a_viewDepth > EndSplitDistances.x)
		return 1;
	return 0;
}

float GetViewDepth(uint2 a_coord)
{
	const float depth = ViewModes::DepthTexture[min(a_coord, ViewModes::RenderSize - 1)];
	return max(ViewModes::CameraNear * ViewModes::CameraFar / (ViewModes::CameraFar - depth * (ViewModes::CameraFar - ViewModes::CameraNear)), ViewModes::CameraNear);
}

[numthreads(8, 8, 1)] void main(uint3 dispatchID : SV_DispatchThreadID) {
	ViewModes::Pixel pixel;
	if (!ViewModes::GetPixel(dispatchID.xy, pixel))
		return;

	const uint cascade = GetCascade(pixel.viewDepth);
	float3 color = CascadeColors[cascade];

	// Cascade 1's start overlaps cascade 0's end; the engine blends the two there, shown as a mix.
	if (cascade == 0 && CascadeCount >= 2 && pixel.viewDepth > StartSplitDistances.y)
		color = lerp(CascadeColors[0], CascadeColors[1], saturate((pixel.viewDepth - StartSplitDistances.y) / max(EndSplitDistances.x - StartSplitDistances.y, 1e-3)));

	// A dark line where a continuous surface crosses into another cascade. Neighbours across a
	// depth jump (an object's silhouette against what is behind it) are skipped: those are not
	// where shadow quality changes on any one surface.
	const float rightDepth = GetViewDepth(pixel.coord + uint2(1, 0));
	const float downDepth = GetViewDepth(pixel.coord + uint2(0, 1));
	const float maxStep = pixel.viewDepth * 0.02;
	const bool rightBorder = abs(rightDepth - pixel.viewDepth) < maxStep && GetCascade(rightDepth) != cascade;
	const bool downBorder = abs(downDepth - pixel.viewDepth) < maxStep && GetCascade(downDepth) != cascade;
	if (rightBorder || downBorder)
		color *= 0.25;

	ViewModes::Write(pixel.coord, color);
}
