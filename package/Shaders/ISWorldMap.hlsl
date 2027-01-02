// Drawn by EnginePorts/ImageSpace, with the FrameBuffer the engine's draw had bound.
#define ORG_SHARED_CONSTANTS
#define ORG_SHARED_FRAMEBUFFER_AT PerGeometryAt
#include "Common/OrgEngineConstants.hlsli"
#include "Common/OrgResources.hlsli"
#define ISWORLDMAP_ORG_RESOURCES(X) X(SHARED, ConstantBuffer, Shared, 0) X(SRV, Texture2D<float4>, ImageTex, 0) X(SRV, Texture2D<float4>, DepthTex, 1) X(SAMPLER, SamplerState, ImageSampler, 0) X(SAMPLER, SamplerState, DepthSampler, 1) X(LATCH, OrgEngineConstantsAt, PerGeometryAt, 2)
ORG_PUSH_BLOCK(ISWORLDMAP_ORG_RESOURCES(ORG_HANDLE))
ISWORLDMAP_ORG_RESOURCES(ORG_RESOURCE)

#include "Common/DummyVSTexCoord.hlsl"
#include "Common/FrameBuffer.hlsli"

typedef VS_OUTPUT PS_INPUT;

struct PS_OUTPUT
{
	float4 Color: SV_Target0;
};

#if defined(PSHADER)
// The engine fills PerGeometry by name. The names are vanilla's, from the BSImagespaceShaderWorldMap constructor.
// TexelSize xy: the blur step. CameraParams yzw: depth linearization. DepthParams x: focus distance, y: largest step,
// z: step per distance, w: scale nearer than focus.
static float4 TexelSize = OrgEngineRow(PerGeometryAt, 0);
static float4 CameraParams = OrgEngineRow(PerGeometryAt, 1);
static float4 DepthParams = OrgEngineRow(PerGeometryAt, 2);

PS_OUTPUT main(PS_INPUT input)
{
	PS_OUTPUT psout;

	float2 adjustedTexCoord = FrameBuffer::GetDynamicResolutionAdjustedScreenPosition(input.TexCoord);

	float depth = DepthTex.Sample(DepthSampler, adjustedTexCoord).x;

	float depthFactor = CameraParams.w / ((1 - depth) * CameraParams.z + CameraParams.y);
	float offsetDelta = min(DepthParams.y, DepthParams.z * abs(depthFactor - DepthParams.x));
#	if defined(NO_SKY)
	if (1 - depth <= 1e-4) {
		offsetDelta = 0;
	}
#	endif
	if (depthFactor < DepthParams.x) {
		offsetDelta *= DepthParams.w;
	}
	float2 startOffset = input.TexCoord - 3 * (TexelSize.xy * offsetDelta);

	// The tap position steps by adding, as vanilla's does, so the taps land on the same texels.
	float4 color = 0;
	float tapX = startOffset.x;
	for (int i = 0; i < 7; ++i) {
		float tapY = startOffset.y;
		for (int j = 0; j < 7; ++j) {
			float2 currentTexCoord = FrameBuffer::GetDynamicResolutionAdjustedScreenPosition(float2(tapX, tapY));
			float4 currentColor = ImageTex.Sample(ImageSampler, currentTexCoord);
			color += currentColor;
			tapY = TexelSize.y * offsetDelta + tapY;
		}
		tapX = TexelSize.x * offsetDelta + tapX;
	}

	psout.Color = 0.0204081628 * color;

	return psout;
}
#endif
