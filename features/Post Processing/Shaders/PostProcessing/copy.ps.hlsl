#include "Common/OrgResources.hlsli"
#include "PostProcessing/ConvertColor.hlsli"
#include "PostProcessing/fullscreen.hlsli"

// PostProcessing::CopyCB.
struct CopyConstants
{
	uint inputGamut;
	uint outputGamut;
	float gamma;
	float scale;  // divides out the scene pre-exposure when Composite did not run
};

#define COPY_RESOURCES(X)                \
	X(SRV, Texture2D<float4>, texSrc, 0) \
	X(LATCH, CopyConstants, Copy, 1)
ORG_PUSH_BLOCK(COPY_RESOURCES(ORG_HANDLE))
COPY_RESOURCES(ORG_RESOURCE)

float4 main(FullscreenTriangleVSOutput input) : SV_Target
{
	const int3 pixel = int3(input.Position.xy, 0);
	const float4 color = texSrc.Load(pixel);
	return ConvertColor(color, Copy.inputGamut, Copy.outputGamut, Copy.gamma, Copy.scale);
}
