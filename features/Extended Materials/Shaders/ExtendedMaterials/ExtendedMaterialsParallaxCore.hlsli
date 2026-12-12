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
	float scale = TerrainMaxWeightedHeightScaleW(w1, w2, params);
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
		// Steps for the contact refinement pass, which subdivides the one coarse step that crossed the surface.
		uint refineSteps = numSteps;

#if defined(LANDSCAPE)
		float marchMipLevels[6] = mipLevels;
		[branch] if (TerrainParallaxQuality() != TerrainParallaxQualityHigh)
		{
			// A step finer than one texel of the sampled mip finds no new surface detail, so the coarse
			// march takes about one step per texel the ray crosses, capped at the distance-based count above.
			// Refinement then splits the crossing step into at most 8 (Performance: 4) and the secant below
			// interpolates the rest.
			const bool performance = TerrainParallaxQuality() == TerrainParallaxQualityPerformance;
			const float marchMipBias = performance ? 1.0 : 0.0;
			[unroll] for (uint mipIndex = 0; mipIndex < 6; mipIndex++)
				marchMipLevels[mipIndex] = mipLevels[mipIndex] + marchMipBias;
			const float stepsPerTexel = performance ? 0.5 : 1.0;
			const float texelsCrossed = maxHeight * length(viewDirTS.xy) * maxTexDim * exp2(-marchMipLevels[0]) * stepsPerTexel;
			const uint footprintSteps = max(4, (uint(ceil(texelsCrossed)) + 2) & ~3);
			numSteps = min(numSteps, footprintSteps);
			refineSteps = min(numSteps, performance ? 4 : 8);
		}
#endif

		float stepSize = rcp(numSteps);

		float2 offsetPerStep = viewDirTS.xy * float2(maxHeight, maxHeight) * stepSize.xx;
		float2 prevOffset = viewDirTS.xy * float2(minHeight, minHeight) + coords.xy;

		float prevBound = 1.0;
		float prevHeight = 1.0;

		float2 pt1 = 0;
		float2 pt2 = 0;

		bool contactRefinement = false;

#if defined(LANDSCAPE)
		// Every step blends with the same weights, so their normalization and log2 terms are hoisted out of the march.
		TerrainHeightBlend heightBlendSetup = PrepareTerrainHeightBlend(blendFactor, w1, w2, params);
#endif

		[loop] while (numSteps > 0)
		{
			float4 currentOffset[2];
			currentOffset[0] = prevOffset.xyxy - float4(1, 1, 2, 2) * offsetPerStep.xyxy;
			currentOffset[1] = prevOffset.xyxy - float4(3, 3, 4, 4) * offsetPerStep.xyxy;
			float4 currentBound = prevBound.xxxx - float4(1, 2, 3, 4) * stepSize;

			float4 currHeight;
#if defined(LANDSCAPE)
#	if defined(TRUE_PBR)
			currHeight = GetTerrainHeightQuadRayMarch(noise, input, currentOffset[0].xy, currentOffset[0].zw, currentOffset[1].xy, currentOffset[1].zw, marchMipLevels, params, heightBlendSetup, w1, w2, sharedOffset, weights) * scalercp + 0.5;
#	else
			currHeight = GetTerrainHeightQuadRayMarch(noise, input, currentOffset[0].xy, currentOffset[0].zw, currentOffset[1].xy, currentOffset[1].zw, marchMipLevels, params, heightBlendSetup, w1, w2, sharedOffset, weights) + 0.5;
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
					numSteps = refineSteps;
					stepSize /= (float)refineSteps;
					offsetPerStep /= (float)refineSteps;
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
// With EM_PARALLAX_CUSTOM_HEIGHT the taps read EMParallaxCustomHeight, and the caller passes sh0 from it.
float GetParallaxSoftShadowMultiplier(float2 coords, float mipLevel, float3 L, float sh0, Texture2D<float4> tex, SamplerState texSampler, uint channel, float quality, float noise, DisplacementParams params, bool applyMeshTV, StochasticOffsets meshOffset)
{
	[branch] if (quality > 0.0)
	{
		sh0 = AdjustDisplacementNormalized(sh0, params);
		uint tapCount = ParallaxShadowTapCount(quality);
		float shadowStrength = ShadowIntensity * (4.0 / tapCount);
		float2 rayDir = L.xy * 0.1 * params.HeightScale;
		float4 multipliers = rcp((float4(1, 2, 3, 4) + noise));
		float4 sh = sh0.xxxx;
#	if defined(EM_PARALLAX_CUSTOM_HEIGHT)
		sh.x = AdjustDisplacementNormalized(EMParallaxCustomHeight(coords + rayDir * multipliers.x, mipLevel), params);
		if (quality > 0.25)
			sh.y = AdjustDisplacementNormalized(EMParallaxCustomHeight(coords + rayDir * multipliers.y, mipLevel), params);
		if (quality > 0.5)
			sh.z = AdjustDisplacementNormalized(EMParallaxCustomHeight(coords + rayDir * multipliers.z, mipLevel), params);
		if (quality > 0.75)
			sh.w = AdjustDisplacementNormalized(EMParallaxCustomHeight(coords + rayDir * multipliers.w, mipLevel), params);
#	else
#		if defined(TERRAIN_VARIATION)
		[branch] if (applyMeshTV)
		{
			sh.x = AdjustDisplacementNormalized(StochasticHeightChannel(tex, texSampler, coords + rayDir * multipliers.x, mipLevel, channel, meshOffset), params);
			if (quality > 0.25)
				sh.y = AdjustDisplacementNormalized(StochasticHeightChannel(tex, texSampler, coords + rayDir * multipliers.y, mipLevel, channel, meshOffset), params);
			if (quality > 0.5)
				sh.z = AdjustDisplacementNormalized(StochasticHeightChannel(tex, texSampler, coords + rayDir * multipliers.z, mipLevel, channel, meshOffset), params);
			if (quality > 0.75)
				sh.w = AdjustDisplacementNormalized(StochasticHeightChannel(tex, texSampler, coords + rayDir * multipliers.w, mipLevel, channel, meshOffset), params);
		}
		else
#		endif
		{
			sh.x = AdjustDisplacementNormalized(tex.SampleLevel(texSampler, coords + rayDir * multipliers.x, mipLevel)[channel], params);
			if (quality > 0.25)
				sh.y = AdjustDisplacementNormalized(tex.SampleLevel(texSampler, coords + rayDir * multipliers.y, mipLevel)[channel], params);
			if (quality > 0.5)
				sh.z = AdjustDisplacementNormalized(tex.SampleLevel(texSampler, coords + rayDir * multipliers.z, mipLevel)[channel], params);
			if (quality > 0.75)
				sh.w = AdjustDisplacementNormalized(tex.SampleLevel(texSampler, coords + rayDir * multipliers.w, mipLevel)[channel], params);
		}
#	endif
		return 1.0 - saturate(dot(max(0, sh - sh0), shadowStrength));
	}
	return 1.0;
}

#endif

#endif  // EXTENDED_MATERIALS_PARALLAX_CORE_HLSLI
