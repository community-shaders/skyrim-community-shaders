// Drawn by EnginePorts/ImageSpace, with the FrameBuffer the engine's draw had bound.
#define ORG_SHARED_CONSTANTS
#define ORG_SHARED_FRAMEBUFFER_AT PerGeometryAt
#include "Common/OrgEngineConstants.hlsli"
#include "Common/OrgResources.hlsli"
#define ISBLUR_ORG_RESOURCES(X) X(SHARED, ConstantBuffer, Shared, 0) X(SRV, Texture2D<float4>, ImageTex, 0) X(SRV, Texture2D<float4>, AvgLumTex, 1) X(SAMPLER, SamplerState, ImageSampler, 0) X(SAMPLER, SamplerState, AvgLumSampler, 1) X(LATCH, OrgEngineConstantsAt, PerGeometryAt, 2)
ORG_PUSH_BLOCK(ISBLUR_ORG_RESOURCES(ORG_HANDLE))
ISBLUR_ORG_RESOURCES(ORG_RESOURCE)

#include "Common/Color.hlsli"
#include "Common/DummyVSTexCoord.hlsl"
#include "Common/FrameBuffer.hlsli"

typedef VS_OUTPUT PS_INPUT;

struct PS_OUTPUT
{
	float4 Color: SV_Target0;
};

#if defined(PSHADER)
// BlurRadius has a row of its own in the cbuffer: BlurOffsets starts at c3.
static float4 BlurBrightPass = OrgEngineRow(PerGeometryAt, 0);
static float4 BlurScale = OrgEngineRow(PerGeometryAt, 1);
static float BlurRadius = OrgEngineRow(PerGeometryAt, 2).x;
// Read by row, not copied to an array: see Common/OrgEngineConstants.hlsli.
float4 GetBlurOffset(uint index) { return OrgEngineRow(PerGeometryAt, 3 + index); }

float4 GetImageColor(float2 texCoord, float blurScale)
{
	return ImageTex.Sample(ImageSampler, texCoord) * float4(blurScale.xxx, 1);
}

PS_OUTPUT main(PS_INPUT input)
{
	PS_OUTPUT psout;

	float4 color = 0;

#	if defined(TEXTAP)
	int blurRadius = TEXTAP;
#	else
	uint blurRadius = asuint(BlurRadius);
#	endif
	float2 blurScale = BlurScale.zw;
#	if !defined(TEXTAP) || !defined(COLORRANGE)
	blurScale = 1;
#	endif

	for (int blurIndex = 0; blurIndex < blurRadius; ++blurIndex) {
		const float4 blurOffset = GetBlurOffset(blurIndex);
		float2 screenPosition = blurOffset.xy + input.TexCoord.xy;
		float4 imageColor = 0;
		[branch] if (BlurScale.x < 0.5)
		{
			imageColor = GetImageColor(FrameBuffer::GetDynamicResolutionAdjustedScreenPosition(screenPosition), blurScale.y);
		}
		else
		{
			imageColor = GetImageColor(screenPosition, blurScale.y);
		}
#	if defined(BRIGHTPASS)
		imageColor = BlurBrightPass.y * max(0, -BlurBrightPass.x + imageColor);
#	endif
		color += imageColor * blurOffset.z;
	}

#	if defined(BRIGHTPASS)
	// Vanilla scales the average luminance texel by the color range, like the image taps.
	float avgLum = Color::RGBToLuminance(AvgLumTex.Sample(AvgLumSampler, input.TexCoord.xy).xyz * blurScale.y);
	color.w = avgLum;
#	endif

	psout.Color = color * float4(blurScale.xxx, 1);

	return psout;
}
#endif
