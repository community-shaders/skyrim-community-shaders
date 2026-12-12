#ifndef EXTENDED_MATERIALS_PARALLAX_CORE_HLSLI
#define EXTENDED_MATERIALS_PARALLAX_CORE_HLSLI

// EM_PARALLAX_CUSTOM_HEIGHT swaps the height texture for EMParallaxCustomHeight in the non-landscape march and soft shadow.
#if defined(LANDSCAPE) && defined(EM_PARALLAX_CUSTOM_HEIGHT)
#	error EM_PARALLAX_CUSTOM_HEIGHT has no landscape path
#endif

#if defined(LANDSCAPE)
float2 GetParallaxCoords(PS_INPUT input, float distance, float2 coords, float mipLevels[6], float maxTexDim, float3 viewDir, float3x3 tbn, float noise, DisplacementParams params[6],
	StochasticOffsets sharedOffset,
	out float2 surfaceHeight,
	out float weights[6])
#else
float2 GetParallaxCoords(float distance, float2 coords, float mipLevel, float3 viewDir, float3x3 tbn, float noise, Texture2D<float4> tex, SamplerState texSampler, uint channel, DisplacementParams params, bool applyMeshTV, StochasticOffsets meshOffset, out float2 surfaceHeight)
#endif
{
	surfaceHeight = float2(0.5, 0.0);
#if defined(LANDSCAPE)
	maxTexDim = maxTexDim;
#endif
	float3 viewDirTS = normalize(mul(tbn, viewDir));
#if defined(LANDSCAPE)
	viewDirTS.xy /= viewDirTS.z * 0.7 + 0.3 + params[0].FlattenAmount;
#else
	viewDirTS.xy /= viewDirTS.z * 0.7 + 0.3 + params.FlattenAmount;
#endif

#if defined(LANDSCAPE)
	float distSq = dot(distance, distance);
	float nearBlendToFar = smoothstep(1024.0 * 1024.0, 2048.0 * 2048.0, distSq);
	float blendFactor = SharedData::extendedMaterialSettings.EnableHeightBlending ? sqrt(saturate(1 - nearBlendToFar)) : 0;
	float4 w1 = lerp(input.LandBlendWeights1, smoothstep(0, 1, input.LandBlendWeights1), blendFactor);
	float2 w2 = lerp(input.LandBlendWeights2.xy, smoothstep(0, 1, input.LandBlendWeights2.xy), blendFactor);
#	if defined(TRUE_PBR)
	float scale = max(params[0].HeightScale * w1.x, max(params[1].HeightScale * w1.y, max(params[2].HeightScale * w1.z, max(params[3].HeightScale * w1.w, max(params[4].HeightScale * w2.x, params[5].HeightScale * w2.y)))));
	float scalercp = rcp(max(scale, 1e-4));
	float maxHeight = 0.1 * scale;
#	else
	float scale = 1;
	float maxHeight = 0.1 * scale;
#	endif
#else
	float nearBlendToFar = 0.0;
	float scale = params.HeightScale;
	float maxHeight = 0.1 * scale;
#endif
	float minHeight = maxHeight * 0.5;

	float2 resultCoords = coords;

#if defined(LANDSCAPE)
	if (nearBlendToFar < 1.0) {
#else
#	if defined(TRUE_PBR)
	if ((PBRFlags & PBR::Flags::InterlayerParallax) != 0 || nearBlendToFar < 1.0)
#	else
	if (nearBlendToFar < 1.0)
#	endif
	{
#endif
		const float maxSteps = 16;
		uint numSteps = uint((maxSteps * (1.0 - nearBlendToFar)) + 0.5);
		numSteps = clamp(numSteps, 4, max(4, uint(scale * maxSteps)));
		numSteps = (numSteps + 2) & ~3;

		float stepSize = rcp(numSteps);

		float2 offsetPerStep = viewDirTS.xy * float2(maxHeight, maxHeight) * stepSize.xx;
		float2 prevOffset = viewDirTS.xy * float2(minHeight, minHeight) + coords.xy;

		float prevBound = 1.0;
		float prevHeight = 1.0;

		float2 pt1 = 0;
		float2 pt2 = 0;

		uint numStepsTemp = numSteps;
		bool contactRefinement = false;

		[loop] while (numSteps > 0)
		{
			float4 currentOffset[2];
			currentOffset[0] = prevOffset.xyxy - float4(1, 1, 2, 2) * offsetPerStep.xyxy;
			currentOffset[1] = prevOffset.xyxy - float4(3, 3, 4, 4) * offsetPerStep.xyxy;
			float4 currentBound = prevBound.xxxx - float4(1, 2, 3, 4) * stepSize;

			float4 currHeight;
#if defined(LANDSCAPE)
#	if defined(TRUE_PBR)
			currHeight = GetTerrainHeightQuadRayMarch(noise, input, currentOffset[0].xy, currentOffset[0].zw, currentOffset[1].xy, currentOffset[1].zw, mipLevels, params, blendFactor, w1, w2, sharedOffset, weights) * scalercp + 0.5;
#	else
			currHeight = GetTerrainHeightQuadRayMarch(noise, input, currentOffset[0].xy, currentOffset[0].zw, currentOffset[1].xy, currentOffset[1].zw, mipLevels, params, blendFactor, w1, w2, sharedOffset, weights) + 0.5;
#	endif
#else
#	if defined(EM_PARALLAX_CUSTOM_HEIGHT)
			// The includer defines EM_PARALLAX_CUSTOM_HEIGHT and float EMParallaxCustomHeight(float2 uv, float mip).
			currHeight.x = EMParallaxCustomHeight(currentOffset[0].xy, mipLevel);
			currHeight.y = EMParallaxCustomHeight(currentOffset[0].zw, mipLevel);
			currHeight.z = EMParallaxCustomHeight(currentOffset[1].xy, mipLevel);
			currHeight.w = EMParallaxCustomHeight(currentOffset[1].zw, mipLevel);
#	else
#		if defined(TERRAIN_VARIATION)
			[branch] if (applyMeshTV)
			{
				currHeight.x = StochasticHeightChannel(tex, texSampler, currentOffset[0].xy, mipLevel, channel, meshOffset);
				currHeight.y = StochasticHeightChannel(tex, texSampler, currentOffset[0].zw, mipLevel, channel, meshOffset);
				currHeight.z = StochasticHeightChannel(tex, texSampler, currentOffset[1].xy, mipLevel, channel, meshOffset);
				currHeight.w = StochasticHeightChannel(tex, texSampler, currentOffset[1].zw, mipLevel, channel, meshOffset);
			}
			else
#		endif
			{
				currHeight.x = tex.SampleLevel(texSampler, currentOffset[0].xy, mipLevel)[channel];
				currHeight.y = tex.SampleLevel(texSampler, currentOffset[0].zw, mipLevel)[channel];
				currHeight.z = tex.SampleLevel(texSampler, currentOffset[1].xy, mipLevel)[channel];
				currHeight.w = tex.SampleLevel(texSampler, currentOffset[1].zw, mipLevel)[channel];
			}
#	endif

			currHeight = AdjustDisplacementNormalized(currHeight, params);
#endif

			bool4 testResult = currHeight >= currentBound;
			[branch] if (any(testResult))
			{
				float2 outOffset = 0;
				[flatten] if (testResult.w)
				{
					outOffset = currentOffset[1].xy;
					pt1 = float2(currentBound.w, currHeight.w);
					pt2 = float2(currentBound.z, currHeight.z);
				}
				[flatten] if (testResult.z)
				{
					outOffset = currentOffset[0].zw;
					pt1 = float2(currentBound.z, currHeight.z);
					pt2 = float2(currentBound.y, currHeight.y);
				}
				[flatten] if (testResult.y)
				{
					outOffset = currentOffset[0].xy;
					pt1 = float2(currentBound.y, currHeight.y);
					pt2 = float2(currentBound.x, currHeight.x);
				}
				[flatten] if (testResult.x)
				{
					outOffset = prevOffset;
					pt1 = float2(currentBound.x, currHeight.x);
					pt2 = float2(prevBound, prevHeight);
				}
				if (contactRefinement) {
					break;
				} else {
					contactRefinement = true;
					prevOffset = outOffset;
					prevBound = pt2.x;
					prevHeight = pt2.y;
					numSteps = numStepsTemp;
					stepSize /= (float)numSteps;
					offsetPerStep /= (float)numSteps;
					continue;
				}
			}

			prevOffset = currentOffset[1].zw;
			prevBound = currentBound.w;
			prevHeight = currHeight.w;
			numSteps -= 4;
		}

		float delta2 = pt2.x - pt2.y;
		float delta1 = pt1.x - pt1.y;
		float denominator = delta2 - delta1;

		float parallaxAmount = 0.0;
		[flatten] if (denominator == 0.0)
		{
			parallaxAmount = 0.0;
		}
		else
		{
			parallaxAmount = (pt1.x * delta2 - pt2.x * delta1) / denominator;
		}

#if defined(TRUE_PBR)
		if ((PBRFlags & PBR::Flags::InterlayerParallax) != 0)
			nearBlendToFar = 0;
		else
#endif
			nearBlendToFar *= nearBlendToFar;
		float offset = (1.0 - parallaxAmount) * -maxHeight + minHeight;
		surfaceHeight = float2(saturate(parallaxAmount), contactRefinement ? (1.0 - nearBlendToFar) * smoothstep(0.0, 0.01, scale) : 0.0);
		resultCoords = lerp(viewDirTS.xy * offset + coords.xy, coords, nearBlendToFar);
	} else {
#if defined(LANDSCAPE)
		weights[0] = input.LandBlendWeights1.x;
		weights[1] = input.LandBlendWeights1.y;
		weights[2] = input.LandBlendWeights1.z;
		weights[3] = input.LandBlendWeights1.w;
		weights[4] = input.LandBlendWeights2.x;
		weights[5] = input.LandBlendWeights2.y;
#endif
		surfaceHeight = float2(0.5, 0.0);
	}

	return resultCoords;
}

#if !defined(LANDSCAPE)
// https://advances.realtimerendering.com/s2006/Tatarchuk-POM.pdf
// Horizon-tested soft shadow; see ParallaxShadowRay. Heights are normalized (AdjustDisplacementNormalized),
// matching the POM march, whose UV offset per height unit is 0.1 * HeightScale.
// With EM_PARALLAX_CUSTOM_HEIGHT the taps read EMParallaxCustomHeight, and the caller passes sh0 from it.
float GetParallaxSoftShadowMultiplier(float2 coords, float mipLevel, float3 L, float sh0, Texture2D<float4> tex, SamplerState texSampler, uint channel, float quality, float noise, DisplacementParams params, bool applyMeshTV, StochasticOffsets meshOffset)
{
	[branch] if (quality > 0.0 && params.HeightScale > 1e-4)
	{
		sh0 = AdjustDisplacementNormalized(sh0, params);
		float2 texDims;
		tex.GetDimensions(texDims.x, texDims.y);
		float texelUV = exp2(mipLevel) * rcp(max(texDims.x, texDims.y));
		float hTop = max(AdjustDisplacementNormalized(0.0, params), AdjustDisplacementNormalized(1.0, params));
		float hRange = max(abs(params.DisplacementScale), 1e-3);
		ParallaxShadowRay ray = MakeParallaxShadowRay(L, 0.1 * params.HeightScale, sh0, hTop, hRange, texelUV);
		[branch] if (!ParallaxShadowRayIsUseful(ray)) return 1.0;

		uint tapCount = ParallaxShadowTapCount(quality);
		float visibility = 1.0;
		[unroll] for (uint i = 0; i < 4; i++)
		{
			[branch] if (i < tapCount)
			{
				float t = ParallaxShadowTapRise(ray, i, tapCount, noise);
				float2 tapUV = coords + ray.uvPerRise * t;
				float h;
#	if defined(EM_PARALLAX_CUSTOM_HEIGHT)
				h = EMParallaxCustomHeight(tapUV, mipLevel);
#	else
#		if defined(TERRAIN_VARIATION)
				[branch] if (applyMeshTV)
					h = StochasticHeightChannel(tex, texSampler, tapUV, mipLevel, channel, meshOffset);
				else
#		endif
					h = tex.SampleLevel(texSampler, tapUV, mipLevel)[channel];
#	endif
				visibility = min(visibility, ParallaxShadowTapVisibility(ray, sh0, t, AdjustDisplacementNormalized(h, params)));
			}
		}
		return ParallaxShadowFinish(visibility);
	}
	return 1.0;
}

#endif

#endif  // EXTENDED_MATERIALS_PARALLAX_CORE_HLSLI
