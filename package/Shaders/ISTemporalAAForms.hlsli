// ISTemporalAA_Water (TAA_BLEND_WATER): vanilla's TAA form that CS's ISTemporalAA.hlsl does not rewrite, and which it includes.
//
// The engine uploads PerGeometry as one 0x60-byte block (AE 108791), not by name, so its rows are fixed. Their values come
// from AE 107278: c0 inverse size and the dynamic-resolution UV limit, c1 the jitter and CS's history reset, c2 the four neighbour weights,
// c3 one texel's UV step, c4 the blend weights, c5 the near and far planes, the menu flag and the mask threshold.
//
// waterMask (t5) is the normals target, whose z marks water. FrameBuffer is the PerFrame the engine's draw had bound.

#define ORG_SHARED_CONSTANTS
#define ORG_SHARED_FRAMEBUFFER_AT PerGeometryAt
#include "Common/OrgEngineConstants.hlsli"
#include "Common/OrgResources.hlsli"
#define ISTEMPORALAA_FORM_ORG_RESOURCES(X) X(SHARED, ConstantBuffer, Shared, 0) X(SRV, Texture2D<float4>, source, 0) X(SRV, Texture2D<float4>, accumulationBuffer, 1) X(SRV, Texture2D<float4>, motionBuffer, 2) X(SRV, Texture2D<float4>, depthBuffer, 3) X(SRV, Texture2D<float4>, effectMask, 4) X(SRV, Texture2D<float4>, waterMask, 5) X(SRV, Texture2D<float4>, waterHistoryBuffer, 6) X(SAMPLER, SamplerState, sourceSampler, 0) X(SAMPLER, SamplerState, accumulationSampler, 1) X(SAMPLER, SamplerState, motionSampler, 2) X(SAMPLER, SamplerState, depthSampler, 3) X(SAMPLER, SamplerState, effectMaskSampler, 4) X(SAMPLER, SamplerState, waterMaskSampler, 5) X(SAMPLER, SamplerState, waterHistorySampler, 6) X(LATCH, OrgEngineConstantsAt, PerGeometryAt, 2)
ORG_PUSH_BLOCK(ISTEMPORALAA_FORM_ORG_RESOURCES(ORG_HANDLE))
ISTEMPORALAA_FORM_ORG_RESOURCES(ORG_RESOURCE)

#include "Common/FrameBuffer.hlsli"

#if defined(PSHADER)
static float4 InverseSize_MaxUV = OrgEngineRow(PerGeometryAt, 0);
static float4 UVOffset_SampleWeight8_Reset = OrgEngineRow(PerGeometryAt, 1);  // w: the history holds nothing to blend with (CS's, the engine leaves it zero)
static float4 SampleWeights0123 = OrgEngineRow(PerGeometryAt, 2);
static float4 SampleWeights4567 = OrgEngineRow(PerGeometryAt, 3);
static float4 LowFrequency_HighFrequency_Sharpen_Overlay = OrgEngineRow(PerGeometryAt, 4);
static float4 NearFar_Menu_EffectThreshold = OrgEngineRow(PerGeometryAt, 5);

#	ifdef HDR_OUTPUT
#		include "ISTemporalAAHdr.hlsli"
#	endif

/** The source's colour. In HDR it goes above 1 in game gamma, so the form works in PQ, and its water history (t6, o2) stays in PQ. */
float3 SampleSource(float2 uv)
{
	float3 color = source.Sample(sourceSampler, uv).xyz;
#	ifdef HDR_OUTPUT
	color = ConvertRenderInput(color);
#	endif
	return color;
}

float2 ClampToImage(float2 uv) { return min(float2(FrameBuffer::DynamicResolutionParams2.z, 1.0), max(uv, 0.0)); }

float GetLuma(float3 color) { return dot(color.yzx, float3(0.5, 0.25, 0.25)); }

/** A bracket's colour: red, blue and luma. The green comes back from the luma. */
float4 FromRedBlueLuma(float3 color)
{
	const float halfGreen = -color.y * 0.25 + (-color.x * 0.25 + color.z);
	return float4(color.x, halfGreen + halfGreen, color.y, color.z);
}

struct TAA_FORM_OUTPUT
{
	float4 Color: SV_Target0;
	float4 History: SV_Target1;  // x: luma, y: how still the pixel is, z: motion
	float4 WaterHistory: SV_Target2;
};

TAA_FORM_OUTPUT main(float4 position : SV_POSITION0, float2 texCoord : TEXCOORD0)
{
	// Later neighbours win a depth tie, and the pixel itself wins over all of them.
	static const int Neighbours = 8;
	static const float2 Offsets[Neighbours] = { { 1, 1 }, { -1, -1 }, { 1, -1 }, { 1, 0 }, { 0, -1 }, { -1, 1 }, { -1, 0 }, { 0, 1 } };
	static const int BottomLeft = 5, Left = 6, Bottom = 7;

	const float2 texel = SampleWeights4567.xy;
	const float2 centerUV = ClampToImage(texCoord);
	float3 colors[Neighbours];
	float lumas[Neighbours];
	float2 nearestUV = texCoord;
	float nearest = 0.0;
	int i;
	[unroll] for (i = 0; i < Neighbours; ++i)
	{
		const float2 uv = texel * Offsets[i] + texCoord;
		const float depth = depthBuffer.Sample(depthSampler, ClampToImage(uv)).x;
		nearest = i == 0 ? depth : min(nearest, depth);
		nearestUV = nearest == depth ? uv : nearestUV;
		colors[i] = SampleSource(ClampToImage(uv));
		lumas[i] = GetLuma(colors[i]);
	}
	const float centerDepth = depthBuffer.Sample(depthSampler, centerUV).x;
	nearest = min(nearest, centerDepth);
	nearestUV = nearest == centerDepth ? texCoord : nearestUV;
	const float3 center = SampleSource(centerUV);
	const float centerLuma = GetLuma(center);

	const float2 motion = motionBuffer.Sample(motionSampler, ClampToImage(nearestUV)).xy;
	const float speed = saturate(sqrt(dot(motion, motion)) / (InverseSize_MaxUV.x * 128.0));
	const float2 previousUV = motion + texCoord;
	const float4 waterHistory = waterHistoryBuffer.Sample(waterHistorySampler, ClampToImage(previousUV));
	const float2 historyUV = min(max(previousUV, 0.0), float2(FrameBuffer::DynamicResolutionParams2.w, 1.0));
	float3 history = accumulationBuffer.Sample(accumulationSampler, historyUV).xyz;
#	ifdef HDR_OUTPUT
	history.x = DecodeFeedbackLuma(history.x);
#	endif
	const bool reset = UVOffset_SampleWeight8_Reset.w != 0.0;
	if (reset)
		history = 0.0;

	// The neighbourhood's colours whose lumas are the nearest above and below the history's.
	static const float Highest = 1.001, Lowest = -0.001;
	const float3 centerBracket = float3(center.xz, centerLuma);
	const bool centerIsBelow = centerLuma < history.x;
	float3 above = !centerIsBelow && centerLuma < Highest ? centerBracket : Highest.xxx;
	float3 below = centerIsBelow && Lowest < centerLuma ? centerBracket : Lowest.xxx;
	float stillness = 4.0;
	[unroll] for (i = Neighbours - 1; i >= 0; --i)
	{
		const float3 bracket = float3(colors[i].xz, lumas[i]);
		const bool isBelow = lumas[i] < history.x;
		above = !isBelow && lumas[i] < above.z ? bracket : above;
		below = isBelow && below.z < lumas[i] ? bracket : below;
	}
	[unroll] for (i = 0; i < Neighbours; ++i)
		stillness -= ceil(-abs(centerLuma - lumas[i]) + 0.2);
	stillness = saturate(saturate(stillness) * 0.25 + history.y * 0.95);

	// Where the pixel is not still, a bracket without a colour takes the other's, and the history is held between them.
	float4 low = FromRedBlueLuma(below);
	float4 high = FromRedBlueLuma(above);
	float historyLuma = history.x;
	const bool isMoving = stillness < 0.9025;
	const bool hasNoHigh = 1.0 < high.w;
	low = isMoving && low.w < 0.0 ? high : low;
	high = isMoving && hasNoHigh ? low : high;
	historyLuma = isMoving ? min(high.w, max(low.w, historyLuma)) : historyLuma;
	const float span = high.w - low.w;
	const float along = 0.01 < span ? (historyLuma - low.w) / span : 0.5;
	float3 historyColor = along * (high.xyz - low.xyz) + low.xyz;

	const float2 effects = effectMask.Sample(effectMaskSampler, centerUV).xy;
	const float waterAmount = waterMask.Sample(waterMaskSampler, centerUV).z;
	const bool isEffect = NearFar_Menu_EffectThreshold.w < effects.x;
	const bool isWater = !isEffect && 0.0001 < waterAmount;
	const bool noHistory = reset || any(previousUV >= 1.0) || 0.0 >= min(previousUV.x, previousUV.y) || NearFar_Menu_EffectThreshold.w < effects.y;
	float3 blurred = colors[Left] * SampleWeights0123.z;
	blurred = colors[BottomLeft] * SampleWeights0123.w + blurred;
	blurred = colors[Bottom] * SampleWeights0123.y + blurred;
	blurred = center * SampleWeights0123.x + blurred;
	const float3 oldWater = noHistory ? 0.0 : waterHistory.xyz;
	float waterAge = isWater ? saturate(waterHistory.w + (1.0 / 255.0)) : 0.0;
	float previousSpeed = history.z;
	[flatten] if (noHistory)
	{
		historyColor = blurred = center;
		historyLuma = centerLuma;
		previousSpeed = waterAge = 0.0;
	}
	const bool showsWater = waterAge >= 8.0 / 255.0;

	// The history counts less where the motion changed.
	const float2 steadiness = max(-abs(speed - previousSpeed) * float2(20.0, 100.0) + 1.0, 0.0);
	const float3 current = steadiness.x * (center - blurred) + blurred;
	const float2 frequencies = LowFrequency_HighFrequency_Sharpen_Overlay.xy;
	const float frequency = speed * (frequencies.x - frequencies.y) + frequencies.y;
	const float still = steadiness.y * stillness;
	float blend = min(steadiness.x, frequency);
	blend = still * (0.99 - blend) + blend;
	float3 color = saturate(blend * (historyColor - current) + current);
#	ifndef HDR_OUTPUT
	// The sharpening overshoots in PQ and leaves dark rims, so HDR goes without it, as the world form does.
	color = saturate((color - blurred) * LowFrequency_HighFrequency_Sharpen_Overlay.z + color);
	color = saturate(LowFrequency_HighFrequency_Sharpen_Overlay.w * (blurred - color) + color);
#	endif

	const float nearPlane = NearFar_Menu_EffectThreshold.x;
	const float farPlane = NearFar_Menu_EffectThreshold.y;
	const float viewDepth = dot(nearPlane.xx, farPlane.xx) / (-(nearest * 2.0 - 1.0) * (farPlane - nearPlane) + (nearPlane + farPlane));
	const float waterBlend = min(max((viewDepth - nearPlane) / (farPlane - nearPlane) * 250.0, 0.1), 0.95) * (waterAmount * -0.84999996 + 0.95);
	const float3 water = saturate((NearFar_Menu_EffectThreshold.z == 0.0 ? waterBlend : 0.95) * (oldWater - current) + current);
	color = showsWater ? water : color;

	TAA_FORM_OUTPUT psout;
#	ifdef HDR_OUTPUT
	psout.Color = float4(ConvertRenderOutput(color), 1.0);
#	else
	psout.Color = float4(color, 1.0);
#	endif
	psout.WaterHistory = float4(isEffect ? oldWater : color, min(waterAge, 8.0 / 255.0));

	const float lumaChange = historyLuma - centerLuma;
	float luma = abs(lumaChange * blend) < 0.01 ? centerLuma : blend * lumaChange + centerLuma;
	luma = saturate((1.0 - effects.y) * (showsWater ? GetLuma(water) : luma));
#	ifdef HDR_OUTPUT
	luma = EncodeFeedbackLuma(luma);
#	endif
	psout.History = float4(luma, still, speed, 1.0);
	return psout;
}
#endif
