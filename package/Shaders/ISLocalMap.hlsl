// Drawn by EnginePorts/ImageSpace, with the FrameBuffer the engine's draw had bound.
#define ORG_SHARED_CONSTANTS
#define ORG_SHARED_FRAMEBUFFER_AT PerGeometryAt
#include "Common/OrgEngineConstants.hlsli"
#include "Common/OrgResources.hlsli"
#define ISLOCALMAP_ORG_RESOURCES(X) X(SHARED, ConstantBuffer, Shared, 0) X(SRV, Texture2D<float4>, ImageTex, 0) X(SAMPLER, SamplerState, ImageSampler, 0) X(LATCH, OrgEngineConstantsAt, PerGeometryAt, 2)
ORG_PUSH_BLOCK(ISLOCALMAP_ORG_RESOURCES(ORG_HANDLE))
ISLOCALMAP_ORG_RESOURCES(ORG_RESOURCE)

#include "Common/Color.hlsli"
#include "Common/DummyVSTexCoord.hlsl"

typedef VS_OUTPUT PS_INPUT;

struct PS_OUTPUT
{
	float4 Color: SV_Target0;
};

#if defined(PSHADER)
static float4 TexelSize = OrgEngineRow(PerGeometryAt, 0);
// The map's form: x nonzero keeps the scene's colours, y nonzero fades to a circle, z nonzero ignores the fog of war, w is the
// lowest opacity before the fog and the fade. A row of zeros is the game's own map.
static float4 MapForm = OrgEngineRow(PerGeometryAt, 1);
// Local Map Enhanced's map, drawn instead when x is nonzero: y brightness, z saturation, w warmth. Then x paper tone, y outline.
static float4 EnhancedForm = OrgEngineRow(PerGeometryAt, 2);
static float4 EnhancedTone = OrgEngineRow(PerGeometryAt, 3);

static const float3 EnhancedLuma = float3(0.2126, 0.7152, 0.0722);

/** The scene's colours under the map's filters, with dark outlines. Opaque wherever the scene is not black or has an outline. */
float4 EnhancedMap(float3 a_scene, float2 a_lumaSlope, float a_luminance, float2 a_uv)
{
	float edge = saturate((length(a_lumaSlope) - 0.03) / 0.3);
	edge *= edge;

	float3 color = saturate(a_scene * EnhancedForm.y);
	color = lerp(dot(color, EnhancedLuma).xxx, color, EnhancedForm.z);
	color *= 1 + EnhancedForm.w * float3(0.12, 0, -0.24);
	float tone = smoothstep(0.02, 0.8, dot(color, EnhancedLuma));
	color = lerp(color, lerp(float3(0.22, 0.16, 0.10), float3(0.92, 0.84, 0.66), tone), EnhancedTone.x);
	color *= 1 - EnhancedTone.y * edge;

	float2 border = smoothstep(0, 0.15, min(a_uv, 1 - a_uv));
	return float4(saturate(color), max(smoothstep(0, 0.06, a_luminance), edge) * border.x * border.y);
}

PS_OUTPUT main(PS_INPUT input)
{
	PS_OUTPUT psout;

	float3 weight = float3(0.5, 0.25, 1);
	float3 colorLR = 0;
	float3 colorBT = 0;
	float2 lumaSlope = 0;
	[unroll] for (int j = -1; j <= 1; ++j)
	{
		[unroll] for (int i = -1; i <= 1; ++i)
		{
			if (i == 0 && j == 0) {
				continue;
			}

			float3 currentColor =
				ImageTex.Sample(ImageSampler, input.TexCoord + float2(i * TexelSize.x, j * TexelSize.y))
					.xyz;

			float centerMul = 1;
			if (i == 0 || j == 0) {
				centerMul = 2;
			}

			colorLR += -i * (centerMul * weight) * currentColor;
			colorBT += -j * (centerMul * weight) * currentColor;
			lumaSlope += float2(i, j) * (centerMul * dot(currentColor, EnhancedLuma));
		}
	}

	float4 colorCC = ImageTex.Sample(ImageSampler, input.TexCoord);
	float luminance = Color::RGBToLuminanceAlternative(colorCC.xyz);

	// The fog of war's batch writes alpha only, over a clear to 1. Without that batch the alpha says nothing about the map.
	float seen = MapForm.z != 0 ? 1 : 1 - colorCC.w;
	if (EnhancedForm.x != 0) {
		psout.Color = EnhancedMap(colorCC.xyz, lumaSlope, luminance, input.TexCoord);
		psout.Color.w *= seen;
		return psout;
	}

	float opacity = dot(4 * (colorLR * colorLR + colorBT * colorBT), 1.75) + luminance;
	if (MapForm.w > 0)
		opacity = max(opacity, MapForm.w);
	float alpha = opacity * seen;

	float2 fromCentre = 2 * abs(input.TexCoord - 0.5);
	float2 edgeFadeFactor = 1 - pow(fromCentre, 5);
	if (MapForm.y != 0) {
		// Opaque up to close to the inscribed circle, where it falls to 0. Squared, it falls as fast as the square's corners do.
		edgeFadeFactor = saturate(1 - pow(dot(fromCentre, fromCentre), 7));
	}

	psout.Color.xyz = MapForm.x != 0 ? colorCC.xyz : 1.04 * luminance;
	psout.Color.w = alpha * edgeFadeFactor.x * edgeFadeFactor.y;

	return psout;
}
#endif
