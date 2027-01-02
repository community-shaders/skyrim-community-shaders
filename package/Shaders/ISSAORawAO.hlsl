// ISSAORawAO and ISSAORawAONoTemporal: the raw ambient obscurance pass, drawn by EnginePorts/ImageSpace with the FrameBuffer the engine's
// draw had bound. Both are built with MOTION_VECTORS; EDITOR is the build without temporal accumulation.

#define ORG_SHARED_CONSTANTS
#define ORG_SHARED_FRAMEBUFFER_AT PerGeometryAt
#include "Common/OrgEngineConstants.hlsli"
#include "Common/OrgResources.hlsli"
#define ISSAORAWAO_ORG_RESOURCES(X) X(SHARED, ConstantBuffer, Shared, 0) X(SRV, Texture2D<float4>, CS_Z_BufferTex, 0) X(SRV, Texture2D<float4>, NormalsTex, 1) X(SRV, Texture2D<float4>, AccumAOTex, 2) X(SRV, Texture2D<float4>, MotionVectorsTex, 3) X(SAMPLER, SamplerState, CS_Z_BufferSampler, 0) X(SAMPLER, SamplerState, NormalsSampler, 1) X(SAMPLER, SamplerState, AccumAOSampler, 2) X(SAMPLER, SamplerState, MotionVectorsSampler, 3) X(LATCH, OrgEngineConstantsAt, PerGeometryAt, 2)
ORG_PUSH_BLOCK(ISSAORAWAO_ORG_RESOURCES(ORG_HANDLE))
ISSAORAWAO_ORG_RESOURCES(ORG_RESOURCE)

#include "Common/DummyVSTexCoord.hlsl"

#if defined(PSHADER)
#	include "Common/FrameBuffer.hlsli"

static float4 g_ProjInfos = OrgEngineRow(PerGeometryAt, 0);
static float4 g_SSAOInfos = OrgEngineRow(PerGeometryAt, 1);
static float4 g_ScreenInfos = OrgEngineRow(PerGeometryAt, 2);
static float4 g_SSAOInfos2 = OrgEngineRow(PerGeometryAt, 3);

#	if defined(EDITOR)
static const int Samples = 15;
static const float AngleStep = 3.3493335;
static const float SampleWeight = 0.33333334;
#	else
static const int Samples = 5;
static const float AngleStep = 2.512;
static const float SampleWeight = 1.0;
#	endif

/** @brief The view position of the centre of a_pixel at view depth a_depth. */
float3 GetViewPosition(float2 a_pixel, float a_depth)
{
	return float3(a_depth * ((a_pixel + 0.5) * g_ProjInfos.xy + g_ProjInfos.zw), a_depth);
}

float4 main(float4 position : SV_POSITION0, float2 texCoord : TEXCOORD0) : SV_Target0
{
	const float2 pixel = texCoord * g_ScreenInfos.xy;
	const int2 cell = (int2)pixel;
	const float2 maxUV = float2(FrameBuffer::DynamicResolutionParams2.z, 1.0);
	const float2 uv = min(max(texCoord, 0.0), maxUV);
	const float viewZ = CS_Z_BufferTex.SampleLevel(CS_Z_BufferSampler, uv, 0.0).x;
	const float3 center = GetViewPosition(trunc(pixel), viewZ);

	// The depth is stored for the blur and the next frame, in two channels.
	const float depth = saturate(viewZ * 0.00014285714);
	const float depthHigh = floor(depth * 256.0);

	float angle = (float)((cell.x * 3) ^ (cell.x * cell.y + cell.y)) * 10.0;
#	if !defined(EDITOR)
	angle += 0.5 >= depth ? g_SSAOInfos.x : 0.0;
#	endif

	const float2 encodedNormal = NormalsTex.SampleGrad(NormalsSampler, min(max(texCoord, 0.0), 1.0), 0.0, 0.0).xy * 4.0 - 2.0;
	const float lengthSquared = dot(encodedNormal, encodedNormal);
	const float3 normal = float3(encodedNormal * sqrt(-lengthSquared * 0.25 + 1.0), -lengthSquared * 0.5 + 1.0) * float3(-1.0, 1.0, -1.0);

	const float radius = g_SSAOInfos.y / viewZ;
	const float4 fromCentre = texCoord.xyxy * 2.0 - 1.0;
	const float bias = dot(fromCentre, fromCentre) + (max(depth - 0.3, 0.0) * 10.0 + g_SSAOInfos.z);

	float occlusion = 0.0;
	[loop] for (int i = 0; i < Samples; ++i)
	{
		const float tap = (float)i + 0.5;
		const float tapAngle = tap * AngleStep + angle;
		const float tapRadius = radius * tap * (1.0 / Samples);
		const int mip = min(max((int)floor(log2(tapRadius)) - 3, 1), 4);
		const float2 offset = tapRadius * float2(cos(tapAngle), sin(tapAngle));
		const float tapZ = CS_Z_BufferTex.SampleLevel(CS_Z_BufferSampler, offset * g_ScreenInfos.zw + texCoord, (float)mip).x;
		const float3 toTap = GetViewPosition((float2)(cell + (int2)offset), tapZ) - center;
		const float distanceSquared = dot(toTap, toTap);
		const float falloff = max(g_SSAOInfos2.y - distanceSquared, 0.0);
		const float amount = max((dot(toTap, normal) - bias) / (distanceSquared + 0.01), 0.0) * (falloff * (falloff * falloff));
		occlusion += amount * (tapZ >= g_SSAOInfos2.w ? 1.0 : 0.0);
	}

	float visibility = log2(max(-(occlusion * g_SSAOInfos.w) * SampleWeight + 1.0, 0.0));
	const float contrast = min(max(g_SSAOInfos2.x, 1e-05), 0.99999);
	visibility = contrast < 0.5 ? exp2(visibility * (contrast + contrast)) : exp2(visibility * (1.0 / (-(contrast - 0.5) * 2.0 + 1.0)));

	// Smooths each 2x2 quad where its depth is flat.
	// The derivatives stay outside the conditions: in a branch they are undefined.
	const float2 quadSide = (float2)(cell & 1) - 0.5;
	const float smoothedX = visibility - ddx_coarse(visibility) * quadSide.x;
	visibility = abs(ddx_coarse(viewZ)) < 0.02 ? smoothedX : visibility;
	const float smoothedY = visibility - ddy_coarse(visibility) * quadSide.y;
	visibility = abs(ddy_coarse(viewZ)) < 0.02 ? smoothedY : visibility;

#	if !defined(EDITOR)
	const float2 motion = MotionVectorsTex.Sample(MotionVectorsSampler, uv).xy;
	// Without motion the direction is NaN, and the clamp after it takes the corner texel. The engine's shader does the same.
	const float2 aheadUV = motion * rsqrt(dot(motion, motion)) * 0.055 + texCoord;
	const float2 motionAhead = MotionVectorsTex.Sample(MotionVectorsSampler, min(maxUV, max(aheadUV, 0.0))).xy;
	const float2 historyUV = min(max(motion + texCoord, 0.0), float2(FrameBuffer::DynamicResolutionParams2.w, 1.0));
	const float3 history = AccumAOTex.Sample(AccumAOSampler, historyUV).xyz;

	// The history counts less where the depth, the motion or the occlusion changed.
	// The engine's weights, 256 / 257 and 1 / 257, are not the exact inverse of how the depth is stored below.
	const float depthMatch = max(-abs(depth - dot(history.yz, float2(0.99610895, 0.0038910506))) * 200.0 + 1.0, 0.0);
	const float2 motionChange = motion - motionAhead;
	const float motionMatch = max(-sqrt(dot(motionChange, motionChange)) * 200.0 + 1.0, 0.2);
	const float visibilityMatch = saturate(-g_SSAOInfos2.z * abs(visibility - history.x) + 1.0);
	visibility = motionMatch * (visibilityMatch * depthMatch) * (history.x - visibility) + visibility;
#	endif

	return float4(depth == 1.0 ? 1.0 : visibility, depthHigh * 0.00390625, depth * 256.0 - depthHigh, 1.0);
}
#endif
