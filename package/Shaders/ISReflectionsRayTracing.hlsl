#include "Common/DummyVSTexCoord.hlsl"
#include "Common/FrameBuffer.hlsli"
#include "Common/GBuffer.hlsli"
#include "Common/MotionBlur.hlsli"
#include "Common/PreExposure.hlsli"
#include "Common/SharedData.hlsli"

#if defined(EXTENDED_HORIZON)
#	include "Common/ExtendedHorizon.hlsli"
#endif

typedef VS_OUTPUT PS_INPUT;

struct PS_OUTPUT
{
	float4 Color: SV_Target0;
};

#if defined(PSHADER)
SamplerState NormalSampler : register(s0);
SamplerState ColorSampler : register(s1);
SamplerState DepthSampler : register(s2);
SamplerState AlphaSampler : register(s3);

Texture2D<float4> NormalTex : register(t0);  // On water, z > 0 and xy is the surface's normal without waves. At full size, as the game's half size copy blends across edges
Texture2D<float4> ColorTex : register(t1);
Texture2D<float4> DepthTex : register(t2);
Texture2D<float4> AlphaTex : register(t3);
TextureCube<float4> SkyReflectionTex : register(t4);
#	if defined(RAYTRACED_GI)
Texture2D<float4> RTGITracedTexture : register(t33);  // w > 0 where RTGI has traced what the water reflects
#	endif

cbuffer PerGeometry : register(b2)
{
	float4 SSRParams : packoffset(c0);  // fReflectionRayThickness in x, fReflectionMarchingRadius in y, fAlphaWeight in z, 1 / fReflectionMarchingRadius in w
	float3 DefaultNormal : packoffset(c1);
};

static const int iterations = 64.0;
static const int binaryIterations = ceil(log2(iterations));

static const float rayLength = 1.0;
static const float skyDepth = 1.0 - 1e-6;
#	ifdef UNIFIED_WATER
static const float maxValidDepth = skyDepth;
#	else
static const float maxValidDepth = 0.9999;
#	endif

float2 ConvertRaySample(float2 raySample)
{
	return FrameBuffer::GetDynamicResolutionAdjustedScreenPosition(raySample);
}

#	if defined(UNIFIED_WATER) && defined(EXTENDED_HORIZON)
static const float maxOriginDepth = ExtendedHorizon::Enabled() ? ExtendedHorizon::SkyDepthThreshold : maxValidDepth;
#	else
static const float maxOriginDepth = maxValidDepth;
#	endif

/**
 * @brief Whether a ray sample can never be a hit, so the march passes over it
 *
 * Depths between maxValidDepth and the sky are skipped. With Unified Water and Extended Horizon, water pixels are
 * skipped too: a ray leaving the water surface upward cannot hit water, and the colour this pass samples at a
 * water pixel is whatever was behind the water. Behind the game's water that is seabed, but behind Extended Horizon's
 * far water it is the sky, which a hit would reflect as bright patches the game's own water never shows.
 */
bool IsSkippedSample(float depth, float2 sampleUV)
{
	if (depth > maxValidDepth && depth <= skyDepth)
		return true;
#	if defined(UNIFIED_WATER) && defined(EXTENDED_HORIZON)
	// The water mask the origin test below reads: z is set on water pixels only
	bool skip = false;
	[branch] if (ExtendedHorizon::Enabled())
	{
		skip = NormalTex.SampleLevel(NormalSampler, ConvertRaySample(sampleUV), 0).z > 0;
	}
	return skip;
#	else
	return false;
#	endif
}

float2 ConvertRaySamplePrevious(float2 raySample)
{
	return FrameBuffer::GetPreviousDynamicResolutionAdjustedScreenPosition(raySample);
}

float4 GetReflectionColor(
	float3 projReflectionDirection,
	float3 projPosition,
	float3 reflectionDirection)
{
	float3 prevRaySample;
	float3 raySample = projPosition;

	for (int i = 0; i < iterations; i++) {
		prevRaySample = raySample;
		raySample = projPosition + (float(i) / float(iterations)) * projReflectionDirection;

		float2 sampleUV = raySample.xy;

		if (FrameBuffer::IsOutsideFrame(sampleUV))
			return 0.0;

		float iterationDepth = DepthTex.SampleLevel(DepthSampler, ConvertRaySample(sampleUV), 0).x;
		if (IsSkippedSample(iterationDepth, sampleUV))
			continue;

		if (saturate((raySample.z - iterationDepth) / SSRParams.y) > 0.0) {
			float3 binaryMinRaySample = prevRaySample;
			float3 binaryMaxRaySample = raySample;
			float3 binaryRaySample = raySample;
			float depthThicknessFactor;

			for (int k = 0; k < binaryIterations; k++) {
				binaryRaySample = lerp(binaryMinRaySample, binaryMaxRaySample, 0.5);

				sampleUV = binaryRaySample.xy;
				iterationDepth = DepthTex.SampleLevel(DepthSampler, ConvertRaySample(sampleUV), 0).x;
				if (IsSkippedSample(iterationDepth, sampleUV)) {
					if (iterationDepth < binaryRaySample.z)
						binaryMaxRaySample = binaryRaySample;
					else
						binaryMinRaySample = binaryRaySample;
					depthThicknessFactor = 0.0;
					continue;
				}

				// Compute expected depth vs actual depth
				depthThicknessFactor = 1.0 - saturate(abs(binaryRaySample.z - iterationDepth) / SSRParams.y);

				if (iterationDepth < binaryRaySample.z)
					binaryMaxRaySample = binaryRaySample;
				else
					binaryMinRaySample = binaryRaySample;
			}

			// Fade based on ray length
			float ssrMarchingRadiusFadeFactor = 1.0 - saturate(length(binaryRaySample - projPosition) / rayLength);

			float2 uvResultScreenCenterOffset = binaryRaySample.xy - 0.5;

			float2 centerDistance = abs(uvResultScreenCenterOffset.xy * 2.0);

			// Fade out around screen edges
			float centerDistanceFadeFactorX = smoothstep(0.0, 0.1, saturate(1.0 - centerDistance.x));
			float centerDistanceFadeFactorY = smoothstep(0.0, 0.5, saturate(1.0 - centerDistance.y));

			float fadeFactor = depthThicknessFactor * ssrMarchingRadiusFadeFactor * centerDistanceFadeFactorX * centerDistanceFadeFactorY;

			if (fadeFactor > 0.0) {
				if (iterationDepth > skyDepth) {
					if (SharedData::InInterior || SharedData::HideSky)
						return 0.0;
					float3 reflectionDirectionWS = FrameBuffer::ViewToWorld(reflectionDirection, false);
					return float4(PreExposure::Encode(SkyReflectionTex.SampleLevel(ColorSampler, reflectionDirectionWS, 0).xyz), fadeFactor);
				}

				float2 finalSampleUV = binaryRaySample.xy;

				float3 color = ColorTex.SampleLevel(ColorSampler, ConvertRaySample(finalSampleUV), 0).xyz;

				// Final sample to world-space
				float4 positionWS = float4(float2(finalSampleUV.x, 1.0 - finalSampleUV.y) * 2.0 - 1.0, iterationDepth, 1.0);
				positionWS = mul(FrameBuffer::CameraViewProjInverse, positionWS);
				positionWS.xyz = positionWS.xyz / positionWS.w;
				positionWS.w = 1.0;

				// Compute camera motion vector
				float2 cameraMotionVector = MotionBlur::GetSSMotionVector(positionWS, positionWS);

				// Reproject alpha from previous frame
				float2 reprojectedRaySample = finalSampleUV + cameraMotionVector;
				float4 alpha = 0.0;

				// Check that the reprojected data is within the frame
				if (!FrameBuffer::IsOutsideFrame(reprojectedRaySample.xy))
					alpha = float4(AlphaTex.SampleLevel(AlphaSampler, ConvertRaySamplePrevious(reprojectedRaySample.xy), 0).xyz, 1.0);

				float3 reflectionColor = color + SSRParams.z * PreExposure::History(alpha.xyz) * alpha.w;
				return float4(reflectionColor, fadeFactor);
			}

			return 0.0;
		}
	}

	return 0.0;
}

PS_OUTPUT main(PS_INPUT input)
{
	PS_OUTPUT psout;
	psout.Color = 0;

#	ifndef ENABLESSR
	// Disable SSR raymarch
	return psout;
#	endif

	float2 uv = input.TexCoord;
	float2 screenPosition = FrameBuffer::GetDynamicResolutionAdjustedScreenPosition(uv);

	float2 size;
	NormalTex.GetDimensions(size.x, size.y);
	float3 water = NormalTex.Load(int3(screenPosition * size, 0)).xyz;
	[branch] if (water.z <= 0)
	{
		return psout;
	}
#	if defined(RAYTRACED_GI)
	RTGITracedTexture.GetDimensions(size.x, size.y);
	[branch] if (RTGITracedTexture.Load(int3(screenPosition * size, 0)).w > 0)
	{
		return psout;
	}
#	endif

	float3 viewNormal = FrameBuffer::WorldToView(GBuffer::DecodeNormal(water.xy), false);

	float depth = DepthTex.SampleLevel(DepthSampler, screenPosition, 0).x;
	[branch] if (depth > maxOriginDepth)
	{
		return psout;
	}

	float4 positionVS = float4(float2(uv.x, 1.0 - uv.y) * 2.0 - 1.0, depth, 1.0);
	positionVS = mul(FrameBuffer::CameraProjInverse, positionVS);
	positionVS.xyz = positionVS.xyz / positionVS.w;

	float3 viewPosition = positionVS.xyz;
	float3 viewDirection = normalize(viewPosition);

	float3 reflectionDirection = reflect(viewDirection, viewNormal);
	float viewAttenuation = saturate(dot(viewDirection, reflectionDirection));
	[branch] if (viewAttenuation < 0)
	{
		return psout;
	}

	float4 clipReflectionDirection = mul(FrameBuffer::CameraProj, float4(reflectionDirection, 0.0));
	float3 ndcPosition = float3(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), depth);
	float3 projReflectionDirection = clipReflectionDirection.xyz - ndcPosition * clipReflectionDirection.w;
	projReflectionDirection.xy *= float2(0.5, -0.5);
	float directionLengthSquared = dot(projReflectionDirection, projReflectionDirection);
	if (directionLengthSquared <= 0.0)
		return psout;
	projReflectionDirection *= rsqrt(directionLengthSquared) * rayLength;

	float3 projPosition = float3(uv, depth);

	psout.Color = GetReflectionColor(projReflectionDirection, projPosition, reflectionDirection);

	return psout;
}
#endif
