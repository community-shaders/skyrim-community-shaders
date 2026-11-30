///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
// Copyright (C) 2016-2021, Intel Corporation
//
// SPDX-License-Identifier: MIT
///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
//
// XeGTAO is based on GTAO/GTSO "Jimenez et al. / Practical Real-Time Strategies for Accurate Indirect Occlusion",
// https://www.activision.com/cdn/research/Practical_Real_Time_Strategies_for_Accurate_Indirect_Occlusion_NEW%20VERSION_COLOR.pdf
//
// Implementation:  Filip Strugar (filip.strugar@intel.com), Steve Mccalla <stephen.mccalla@intel.com>         (\_/)
// Version:         (see XeGTAO.h)                                                                            (='.'=)
// Details:         https://github.com/GameTechDev/XeGTAO                                                     (")_(")
//
///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
//
// with additional edits by FiveLimbedCat/ProfJack
//
// More references:
//
// Screen Space Indirect Lighting with Visibility Bitmask
//  https://arxiv.org/abs/2301.11376
//
// Exploring Raytraced Future in Metro Exodus
//  https://developer.download.nvidia.com/video/gputechconf/gtc/2019/presentation/s9985-exploring-ray-traced-future-in-metro-exodus.pdf
//
///////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

#define ORG_SHARED_CONSTANTS
#include "Common/OrgResources.hlsli"

#define GI_TRACE_RESOURCES(X)                         \
	X(SHARED, ConstantBuffer, Shared, 0)              \
	X(EXTERN_LATCH, SSGIConstants, SsgiFrame, 1)      \
	X(EXTERN, SamplerState, samplerPointClamp, 0)     \
	X(EXTERN, SamplerState, samplerLinearClamp, 1)    \
	X(SRV, Texture2D<float>, srcWorkingDepth, 0)      \
	X(SRV, Texture2D<float4>, srcNormalRoughness, 1)  \
	X(SRV, Texture2D<float3>, srcRadiance, 2)         \
	X(SRV, Texture2D<unorm float2>, srcNoise, 3)      \
	X(SRV, Texture2D<unorm float>, srcAccumFrames, 4) \
	X(SRV, Texture2D<float4>, srcPrevY, 5)            \
	X(SRV, Texture2D<float2>, srcPrevCoCg, 6)         \
	X(SRV, Texture2D<float4>, srcPrevGISpecular, 7)   \
	X(SRV, Texture2D<float2>, srcNormal, 8)           \
	X(SRV, Texture2D<unorm float>, srcPrevAo, 9)      \
	X(UAV, RWTexture2D<unorm float>, outAo, 0)        \
	X(UAV, RWTexture2D<float4>, outY, 1)              \
	X(UAV, RWTexture2D<float2>, outCoCg, 2)           \
	X(UAV, RWTexture2D<float4>, outGISpecular, 3)     \
	X(UAV, RWTexture2D<half3>, outPrevGeo, 4)
ORG_PUSH_BLOCK(GI_TRACE_RESOURCES(ORG_HANDLE))

#include "Common/Color.hlsli"
#include "Common/FastMath.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "Common/GBuffer.hlsli"
#include "Common/Math.hlsli"
#include "Common/Spherical Harmonics/SphericalHarmonics.hlsli"
#include "ScreenSpaceGI/common.hlsli"

GI_TRACE_RESOURCES(ORG_RESOURCE)
#ifdef SSGI_RESOLVED_AO_OUTPUT
RWTexture2D<unorm float> outAoResolved : register(u5);
#endif

float GetDepthFade(float depth)
{
	return saturate((depth - SsgiFrame.DepthFadeRange.x) * SsgiFrame.DepthFadeScaleConst);
}

// Engine-specific screen & temporal noise loader
float2 SpatioTemporalNoise(uint2 pixCoord, uint temporalIndex)  // without TAA, temporalIndex is always 0
{
	// noise texture from https://github.com/electronicarts/fastnoise
	// 128x128x64
	uint2 noiseCoord = (pixCoord % 128) + uint2(0, (temporalIndex % 64) * 128);
	return srcNoise.Load(uint3(noiseCoord, 0));
}

// [Walter et al. 2007, "Microfacet models for refraction through rough surfaces"]
float GetNormalDistributionFunctionGGX(float roughness, float NdotH)
{
	float a = roughness * roughness;
	float a2 = a * a;
	float d = max((NdotH * a2 - NdotH) * NdotH + 1, 1e-5);
	return a2 / (Math::PI * d * d);
}

// [Heitz 2014, "Understanding the Masking-Shadowing Function in Microfacet-Based BRDFs"]
float GetVisibilityFunctionSmithJointApprox(float roughness, float NdotV, float NdotL)
{
	float a = roughness * roughness;
	float visSmithV = NdotL * (NdotV * (1 - a) + a);
	float visSmithL = NdotV * (NdotL * (1 - a) + a);
	float vis = visSmithV + visSmithL;
	return vis > 0 ? (0.5 / vis) : 0;
}

uint HorizonBitmask(float2 angleRange)
{
	uint2 bitsRange = uint2(round(angleRange.x * 32u), round((angleRange.y - angleRange.x) * 32u));
	return (bitsRange.y >= 32u ? 0xFFFFFFFFu : ((1u << bitsRange.y) - 1u)) << bitsRange.x;
}

// FastMath::ACos(1 + e) returns ~-1e35: fastSqrtNR0 of a negative.
float ACosClamped(float x)
{
	return FastMath::ACos(clamp(x, -1, 1));
}

// Back-side horizon for the thickness offset; expanding |d - v*T|^2 cancels.
float HorizonCosBack(float3 sampleDelta, float3 viewVec, float thickness)
{
	float3 back = sampleDelta - viewVec * thickness;
	return dot(back, viewVec) * rsqrt(max(dot(back, back), EPSILON_LENGTH_SQ));
}

void CalculateGI(
	uint2 dtid, float2 uv, float viewspaceZ, float3 viewspaceNormal,
	out float o_ao, out sh2 o_currY, out float2 o_currCoCg, out float4 o_currGIAOSpecular)
{
	const float2 frameScale = SsgiFrame.FrameDim * SsgiFrame.RcpTexDim;

	float2 normalizedScreenPos = uv;

	const float rcpNumSlices = rcp((float)SsgiFrame.NumSlices);
	const float rcpNumSteps = rcp((float)SsgiFrame.NumSteps);

	// if the offset is under approx pixel size (pixelTooCloseThreshold), push it out to the minimum distance
	const float pixelTooCloseThreshold = 1.3;
	// approx viewspace pixel size at pixCoord; approximation of NDCToViewspace( uv.xy + ViewportSize.xy, pixCenterPos.z ).xy - pixCenterPos.xy;
	const float2 pixelDirRBViewspaceSizeAtCenterZ = viewspaceZ.xx * SsgiFrame.NDCToViewMul.xy * RCP_OUT_FRAME_DIM;

	float screenspaceRadius = SsgiFrame.EffectRadius / pixelDirRBViewspaceSizeAtCenterZ.x;
	screenspaceRadius = max(SsgiFrame.MinScreenRadius, screenspaceRadius);
	// this is the min distance to start sampling from to avoid sampling from the center pixel (no useful data obtained from sampling center pixel)
	const float minS = pixelTooCloseThreshold / screenspaceRadius;

	//////////////////////////////////////////////////////////////////

	// Use screen-space position for noise indexing.
	uint2 noiseCoord = uint2(normalizedScreenPos * OUT_FRAME_DIM);
	const float2 localNoise = SpatioTemporalNoise(noiseCoord, SharedData::FrameCount);
	const float noiseSlice = localNoise.x;
	const float noiseStep = localNoise.y;

	//////////////////////////////////////////////////////////////////

	const float3 pixCenterPos = ScreenToViewPosition(normalizedScreenPos, viewspaceZ);
	const float3 viewVec = normalize(-pixCenterPos);
#ifdef GI_SPECULAR
	const float NoV = clamp(dot(viewVec, viewspaceNormal), 1e-5, 1);
#endif

	// flip foliage normal
	if (dot(viewVec, pixCenterPos) > 0)
		viewspaceNormal = -viewspaceNormal;

	float visibility = 0;
	float visibilitySpecular = 0;
	float4 radianceY = 0;
	float2 radianceCoCg = 0;
	// SH, YCoCg and the rotation are linear: sum hits raw, convert once.
	float3 radianceSum = 0;
	float3 radianceDirY = 0;
	float3 radianceSpecular = 0;

#ifdef GI_SPECULAR
	const float roughness = max(0.2, saturate(1 - FULLRES_LOAD(srcNormalRoughness, dtid, uv * frameScale, samplerLinearClamp).z));  // can't handle low roughness
	const float coneHalfAngles = max(5e-2, specularLobeHalfAngle(roughness));                                                       // not too small
	const float rcpTwoConeHalfAngles = 0.5 / coneHalfAngles;
#endif

	for (uint slice = 0; slice < SsgiFrame.NumSlices; slice++) {
		float phi = (Math::PI * rcpNumSlices) * (slice + noiseSlice);
		float3 directionVec = 0;
		sincos(phi, directionVec.y, directionVec.x);

		// convert to px units for later use
		float2 omega = float2(directionVec.x, -directionVec.y) * screenspaceRadius;

		// Per-slice constant for per-step mip selection: log2(length(s * omega)) decomposes
		// to log2(s) + logLenOmega for s >= 0. 0.5 * log2(dot) folds length() into a single log2.
		const float logLenOmega = 0.5 * log2(max(dot(omega, omega), EPSILON_LENGTH_SQ));

		const float3 orthoDirectionVec = directionVec - (dot(directionVec, viewVec) * viewVec);
		const float3 axisVec = normalize(cross(orthoDirectionVec, viewVec));

		float3 projectedNormalVec = viewspaceNormal - axisVec * dot(viewspaceNormal, axisVec);
		// 1/length(v) == rsqrt(dot(v,v)). max() guards against a zero-length projection.
		float rcpProjectedNormalVecLength = rsqrt(max(dot(projectedNormalVec, projectedNormalVec), EPSILON_LENGTH_SQ));
		float signNorm = sign(dot(orthoDirectionVec, projectedNormalVec));
		float cosNorm = saturate(dot(projectedNormalVec, viewVec) * rcpProjectedNormalVecLength);

		float n = signNorm * FastMath::ACos(cosNorm);

		uint bitmask = 0;
#ifdef GI
		uint bitmaskGI = 0;
#	ifdef GI_SPECULAR
		uint bitmaskGISpecular = 0;
		float3 domVec = getSpecularDominantDirection(viewspaceNormal, viewVec, roughness);
		float3 projectedDomVec = normalize(domVec - axisVec * dot(domVec, axisVec));
		float nDom = sign(dot(orthoDirectionVec, projectedDomVec)) * FastMath::ACos(saturate(dot(projectedDomVec, viewVec)));
#	endif
#endif

		// R1 sequence (http://extremelearning.com.au/unreasonable-effectiveness-of-quasirandom-sequences/)
		float stepNoise = frac(noiseStep + slice * 0.6180339887498948482);

		[unroll] for (int sideSign = -1; sideSign <= 1; sideSign += 2)
		{
			[loop] for (uint step = 0; step < SsgiFrame.NumSteps; step++)
			{
				float s = (step + stepNoise) * rcpNumSteps;
				s *= s;     // default 2 is fine
				s += minS;  // avoid sampling center pixel

				float2 sampleOffset = s * omega;

				float2 samplePxCoord = dtid + .5 + sampleOffset * sideSign;
				float2 sampleUV = samplePxCoord * RCP_OUT_FRAME_DIM;

				float2 sampleScreenPos = sampleUV;
				[branch] if (any(sampleScreenPos > 1.0) || any(sampleScreenPos < 0.0)) continue;

				// Mip level grows with pixel-space distance from the centre.
				// logLenOmega is the per-slice log2 of |omega|. s > 0 since s += minS > 0.
				float mipLevel = clamp(log2(s) + logLenOmega - 3.3, 0, 5);
				float mipLevelRadiance = mipLevel;
#if defined(HALF_RES)
				mipLevel = max(mipLevel, 1);
				mipLevelRadiance = max(mipLevelRadiance, 2);
#elif defined(QUARTER_RES)
				mipLevel = max(mipLevel, 2);
				mipLevelRadiance = max(mipLevelRadiance, 3);
#else
				mipLevelRadiance = max(mipLevelRadiance, 1);
#endif

				float SZ = srcWorkingDepth.SampleLevel(samplerPointClamp, sampleUV * frameScale, mipLevel);

				// Reconstruct sample viewspace position for correct horizon angles.
				float3 samplePos = ScreenToViewPosition(sampleScreenPos, SZ);
				// Reject if the depth differs too much from the center pixel.
				float3 sampleDelta = samplePos - pixCenterPos;

				float dd = dot(sampleDelta, sampleDelta);
				float dv = dot(sampleDelta, viewVec);
				float rcpDist = rsqrt(max(dd, EPSILON_LENGTH_SQ));
				float angleFront = ACosClamped(dv * rcpDist);
				float angleBack = ACosClamped(HorizonCosBack(sampleDelta, viewVec, SsgiFrame.Thickness));
				float2 angleRange = -sideSign * (sideSign == -1 ? float2(angleFront, angleBack) : float2(angleBack, angleFront));
				// The math: https://www.desmos.com/calculator/je4y5ved2j
				// Using smoothstep for cos: https://discord.com/channels/586242553746030596/586245736413528082/1102228968247144570
				angleRange = smoothstep(0, 1, (angleRange + n) * Math::INV_PI + .5);

				uint maskedBits = s < SsgiFrame.AORadius ? HorizonBitmask(angleRange) : 0;

#ifdef GI
				// Back-side horizon for GI-radius sampling depth (~300 units).
				float angleBackGI = ACosClamped(HorizonCosBack(sampleDelta, viewVec, 300));
				float2 angleRangeGI = -sideSign * (sideSign == -1 ? float2(angleFront, angleBackGI) : float2(angleBackGI, angleFront));

#	ifdef GI_SPECULAR
				float2 angleRangeSpecular = clamp((angleRangeGI + nDom) * rcpTwoConeHalfAngles, -1, 1) * 0.5 + 0.5;

				uint maskedBitsGISpecular = s < SsgiFrame.GIRadius ? HorizonBitmask(angleRangeSpecular) : 0;
#	endif

				// The math: https://www.desmos.com/calculator/je4y5ved2j
				// Using smoothstep for cos: https://discord.com/channels/586242553746030596/586245736413528082/1102228968247144570
				angleRangeGI = smoothstep(0, 1, (angleRangeGI + n) * Math::INV_PI + .5);

				uint maskedBitsGI = s < SsgiFrame.GIRadius ? HorizonBitmask(angleRangeGI) : 0;

				uint validBits = maskedBitsGI & ~bitmaskGI;
				bool checkGI = validBits;

#	ifdef GI_SPECULAR
				uint overlappedBitsSpecular = maskedBitsGISpecular & ~bitmaskGISpecular;
				checkGI = checkGI || overlappedBitsSpecular;
#	endif

				if (checkGI) {
					// 4 * PI / 32 is folded out of the loop; this factor can be negative.
					float giBoost = 1 + SsgiFrame.GIDistanceCompensation * smoothstep(0, SsgiFrame.GICompensationMaxDist, s * SsgiFrame.EffectRadius);

					// IL
					float3 normalSample = GBuffer::DecodeNormal(srcNormal.SampleLevel(samplerPointClamp, sampleUV * OUT_FRAME_SCALE, mipLevelRadiance));
					if (dot(samplePos, normalSample) > 0)
						normalSample = -normalSample;
					float3 sampleHorizonVec = sampleDelta * rcpDist;
					float frontBackMult = -dot(normalSample, sampleHorizonVec);
					frontBackMult = frontBackMult < 0 ? 0.0 : frontBackMult;  // backface

					if (frontBackMult > 0.f) {
						float3 sampleRadiance = srcRadiance.SampleLevel(samplerPointClamp, sampleUV * OUT_FRAME_SCALE, mipLevelRadiance).rgb * frontBackMult * giBoost * countbits(validBits);
						sampleRadiance = max(sampleRadiance, 0);

						radianceSum += sampleRadiance;
						radianceDirY += Color::RGBToYCoCg(sampleRadiance).r * sampleHorizonVec;

#	ifdef GI_SPECULAR
						// thank u Olivier!
						float NoH = clamp(dot(viewspaceNormal, normalize(viewVec + sampleHorizonVec)), 1e-2, 1);
						float NoL = clamp(dot(viewspaceNormal, sampleHorizonVec), 1e-2, 1);

						float3 specularRadiance = sampleRadiance * countbits(overlappedBitsSpecular);
						specularRadiance *= GetNormalDistributionFunctionGGX(roughness, NoH) * GetVisibilityFunctionSmithJointApprox(roughness, NoV, NoL);
						specularRadiance = max(0, specularRadiance);

						radianceSpecular += specularRadiance;
#	endif
					}
				}
#endif  // GI

				bitmask |= maskedBits;
#ifdef GI
				bitmaskGI |= maskedBitsGI;
#	ifdef GI_SPECULAR
				bitmaskGISpecular |= maskedBitsGISpecular;
#	endif
#endif
			}
		}

		visibility += countbits(bitmask) * 0.03125;

#if defined(GI) && defined(GI_SPECULAR)
		visibilitySpecular += countbits(bitmaskGISpecular) * 0.03125;
#endif
	}

	float depthFade = GetDepthFade(viewspaceZ);

	visibility *= rcpNumSlices;
	visibility = lerp(saturate(visibility), 0, depthFade);
#ifndef SSGI_RESOLVED_AO_OUTPUT
	visibility = ResolveAO(visibility);
#endif

#ifdef GI
	// Specular adds one more 1 / 32 for its own bit count.
	const float radianceScale = 4.0 * Math::PI * 0.03125 * rcpNumSlices;

	float3 radianceDirWS = ViewToWorldVector(radianceDirY, FrameBuffer::CameraViewInverse);
	radianceY = SphericalHarmonics::Evaluate(radianceDirWS);
	radianceY.x *= Color::RGBToYCoCg(radianceSum).r;  // band 0 does not depend on direction
	radianceY *= radianceScale;
	radianceY = lerp(radianceY, 0, depthFade);

	radianceCoCg = Color::RGBToYCoCg(radianceSum).gb * (radianceScale * SsgiFrame.GISaturation);

#	ifdef GI_SPECULAR
	radianceSpecular *= radianceScale * 0.03125;
	radianceSpecular = lerp(radianceSpecular, 0, depthFade);

	visibilitySpecular *= rcpNumSlices;
	visibilitySpecular = lerp(saturate(visibilitySpecular), 0, depthFade);
#	endif
#endif

	o_ao = visibility;
	o_currY = radianceY;
	o_currCoCg = radianceCoCg;
	o_currGIAOSpecular = float4(radianceSpecular, visibilitySpecular);
}

[numthreads(8, 8, 1)] void main(const uint2 dtid : SV_DispatchThreadID) {
	const float2 frameScale = SsgiFrame.FrameDim * SsgiFrame.RcpTexDim;

	uint2 pxCoord = dtid;

	float2 uv = (pxCoord + .5) * RCP_OUT_FRAME_DIM;

	float viewspaceZ = READ_DEPTH(srcWorkingDepth, pxCoord);

	float2 normalSample = FULLRES_LOAD(srcNormal, pxCoord, uv * OUT_FRAME_SCALE, samplerLinearClamp);
	float3 viewspaceNormal = GBuffer::DecodeNormal(normalSample);

	half2 encodedWorldNormal = GBuffer::EncodeNormal(ViewToWorldVector(viewspaceNormal, FrameBuffer::CameraViewInverse));
	outPrevGeo[pxCoord] = half3(viewspaceZ, encodedWorldNormal);

	// Move center pixel slightly towards camera to avoid imprecision artifacts due to depth buffer imprecision; offset depends on depth texture format used
	viewspaceZ *= 0.99920h;  // this is good for FP16 depth buffer

	float currAo = 0;
	float4 currY = 0;
	float2 currCoCg = 0;
	float4 currGIAOSpecular = float4(0, 0, 0, 0);

	bool needGI = viewspaceZ > FP_Z && viewspaceZ < SsgiFrame.DepthFadeRange.y;
	if (needGI) {
		CalculateGI(
			pxCoord, uv, viewspaceZ, viewspaceNormal,
			currAo, currY, currCoCg, currGIAOSpecular);

#ifdef TEMPORAL_DENOISER
		float lerpFactor = rcp(srcAccumFrames[pxCoord] * 255);

		float prevAo = srcPrevAo[pxCoord];
		float4 prevY = srcPrevY[pxCoord];
		float2 prevCoCg = srcPrevCoCg[pxCoord];

		// Clamp history to the local color neighbourhood to prevent ghosting
		// and reduce pops when disocclusion fires (SVGF, Schied 2017).
		// 5-tap cross pattern. Skipped on saturated history: by that point
		// the temporal blend has self-stabilised via prior frames' clamps,
		// so the marginal bounding effect doesn't justify the bandwidth.
		[branch] if (lerpFactor >= 0.15)
		{
			// The neighbours stay inside the area the disocclusion pass wrote this frame. A texel past it holds whatever
			// was there before (an earlier frame's history, or another pass's data if the memory is shared), and past the
			// texture's edge a load is undefined on Vulkan.
			const int2 areaMax = int2(OUT_FRAME_DIM) - 1;
			const int2 pxL = int2(max(int(pxCoord.x) - 1, 0), pxCoord.y);
			const int2 pxR = int2(min(int(pxCoord.x) + 1, areaMax.x), pxCoord.y);
			const int2 pxU = int2(pxCoord.x, max(int(pxCoord.y) - 1, 0));
			const int2 pxD = int2(pxCoord.x, min(int(pxCoord.y) + 1, areaMax.y));
			float4 yL = srcPrevY[pxL];
			float4 yR = srcPrevY[pxR];
			float4 yU = srcPrevY[pxU];
			float4 yD = srcPrevY[pxD];
			float2 cL = srcPrevCoCg[pxL];
			float2 cR = srcPrevCoCg[pxR];
			float2 cU = srcPrevCoCg[pxU];
			float2 cD = srcPrevCoCg[pxD];
			float aL = srcPrevAo[pxL];
			float aR = srcPrevAo[pxR];
			float aU = srcPrevAo[pxU];
			float aD = srcPrevAo[pxD];

			float nMinAo = min(min(min(aL, aR), min(aU, aD)), currAo);
			float nMaxAo = max(max(max(aL, aR), max(aU, aD)), currAo);
			float4 nMinY = min(min(min(yL, yR), min(yU, yD)), currY);
			float4 nMaxY = max(max(max(yL, yR), max(yU, yD)), currY);
			float2 nMinCoCg = min(min(min(cL, cR), min(cU, cD)), currCoCg);
			float2 nMaxCoCg = max(max(max(cL, cR), max(cU, cD)), currCoCg);

			prevAo = clamp(prevAo, nMinAo, nMaxAo);
			prevY = clamp(prevY, nMinY, nMaxY);
			prevCoCg = clamp(prevCoCg, nMinCoCg, nMaxCoCg);
		}

		currAo = lerp(prevAo, currAo, lerpFactor);
		currY = lerp(prevY, currY, lerpFactor);
		currCoCg = lerp(prevCoCg, currCoCg, lerpFactor);
#	ifdef GI_SPECULAR
		currGIAOSpecular = lerp(srcPrevGISpecular[pxCoord], currGIAOSpecular, lerpFactor);
#	endif
#endif
	}
	currY = filterNaN(currY);
	currCoCg = filterNaN(currCoCg);
	currGIAOSpecular = filterNaN(currGIAOSpecular);

	outAo[pxCoord] = currAo;
#if !defined(HALF_RES) && !defined(QUARTER_RES) && defined(SSGI_RESOLVED_AO_OUTPUT)
	outAoResolved[pxCoord] = ResolveAO(currAo);
#endif
	outY[pxCoord] = currY;
	outCoCg[pxCoord] = currCoCg;
#ifdef GI_SPECULAR
	outGISpecular[pxCoord] = currGIAOSpecular;
#endif
}