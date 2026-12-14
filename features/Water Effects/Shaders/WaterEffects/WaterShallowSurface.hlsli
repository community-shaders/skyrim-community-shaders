#ifndef WATER_SHALLOW_SURFACE_HLSLI
#define WATER_SHALLOW_SURFACE_HLSLI

// Shallow-water surface layer for Unified Water.
//
// On shallow water the vanilla refraction fade (refractionMul) stays near zero until the column is deep
// enough to fog, so a few units of water over a shore read as bare refracted ground with no surface. This
// restores a bounded surface contribution (material colour, reflection and sun) over that column, faded in
// from the shore contact line, faded out with depth, and suppressed where the shallow pixel is connected to
// deep water nearby (a probe along the column-depth gradient), so open water keeps its vanilla look.
//
// Depth is standard Z (near 0, far 1) and the view is mono. Requires DepthTex, VPOSOffset and ReflectPlane
// from Water.hlsl, and is compiled only for refracting, depth-sampling surface water (WATER_SHALLOW_SURFACE).

namespace WaterShallowSurface
{
	static const float Strength = 1.0;
	static const float EdgeFadeDepth = 10.0;
	static const float MaximumDistance = 26000.0;
	static const float ConnectionSearchReach = 768.0;
	static const float DeepContextDepth = 192.0;
	static const float DeepContextTransition = 128.0;
	static const float ShallowSurfaceDepth = 256.0;
	static const float MinimumEdgeFadeWidth = 2.0;

	static const float NearDepthMargin = 1e-5;
	static const float CullFadeRange = 2048.0;
	static const float MinimumRange = 1e-4;

	static const float DeepProbeMinRadiusPixels = 4.0;
	static const float DeepProbeMaxRadiusPixels = 512.0;
	static const float DeepProbeReliableRadiusRatio = 0.75;

	/** Reflection over the material colour plus sun, the surface the shallow layer restores. */
	float3 GetSurfaceColor(float3 materialColor, float3 reflectionColor, float reflectionWeight,
		float3 sunColor, float sunWeight)
	{
		return lerp(materialColor, reflectionColor, reflectionWeight) + sunColor * sunWeight;
	}

	/** The vanilla refraction/water composite, then the surface layer over it by its weight. */
	float3 CompositeSurfaceLayer(float3 refractionColor, float3 waterColor, float waterOpacity,
		float3 surfaceColor, float layerWeight)
	{
		float3 compositeColor = lerp(refractionColor, waterColor, waterOpacity);
		[branch] if (layerWeight > 0.0)
		{
			compositeColor = lerp(compositeColor, surfaceColor, layerWeight);
		}
		return compositeColor;
	}

	/** Scene depth that is finite, in range, in front of the empty-sky depth and behind the near plane. */
	bool IsSceneDepthValid(float rawDepth)
	{
#if defined(HORIZON_FIX)
		const float emptyDepth = HorizonFix::EmptyDepthThreshold;
#else
		const float emptyDepth = 1.0;
#endif
		return isfinite(rawDepth) && rawDepth >= NearDepthMargin && rawDepth < emptyDepth && rawDepth <= 1.0;
	}

	int2 GetDepthRenderDimensions()
	{
		return max(int2(1, 1), int2(round(SharedData::BufferDim.xy * FrameBuffer::DynamicResolutionParams1.xy)));
	}

	bool IsDepthPixelInBounds(int2 pixelPosition, int2 renderDimensions)
	{
		return all(pixelPosition >= 0) && all(pixelPosition < renderDimensions);
	}

	/** World position (camera-relative) of a depth sample at a logical screen UV. */
	bool TryReconstructPosition(float2 logicalUV, float rawDepth, out float3 position)
	{
		position = 0.0.xxx;
		if (!all(isfinite(logicalUV)) || !isfinite(rawDepth))
			return false;
		float2 clipPosition = (logicalUV * 2.0 - 1.0) * float2(1.0, -1.0);
		float4 positionH = mul(FrameBuffer::CameraViewProjInverse, float4(clipPosition, rawDepth, 1.0));
		if (!all(isfinite(positionH)) || abs(positionH.w) <= 1e-6)
			return false;
		position = positionH.xyz / positionH.w;
		return all(isfinite(position));
	}

	bool TryGetScenePosition(float2 logicalUV, float rawDepth, out float3 scenePosition)
	{
		scenePosition = 0.0.xxx;
		return IsSceneDepthValid(rawDepth) && TryReconstructPosition(logicalUV, rawDepth, scenePosition);
	}

	/** Fades the layer out over the last CullFadeRange units (at most a quarter of the range) before maximumDistance. */
	float GetAvailability(float viewDistance, float maximumDistance)
	{
		if (!isfinite(viewDistance) || !isfinite(maximumDistance) || maximumDistance <= 0.0)
			return 0.0;
		float fadeRange = min(CullFadeRange, 0.25 * maximumDistance);
		return 1.0 - smoothstep(maximumDistance - fadeRange, maximumDistance, viewDistance);
	}

	/** Fades in from the shore contact line over blendRange units, widened to minimumFadePixels of depth footprint so it never aliases. */
	float GetShoreContactWeight(float columnDepth, float blendRange, float minimumFadePixels, float depthFootprint)
	{
		if (!isfinite(columnDepth) || columnDepth < 0.0 || !isfinite(blendRange) || !isfinite(minimumFadePixels))
			return 0.0;
		float adaptiveRange = isfinite(depthFootprint) ? max(minimumFadePixels, 0.0) * max(depthFootprint, 0.0) : 0.0;
		float effectiveRange = max(max(blendRange, 0.0), adaptiveRange);
		return effectiveRange <= MinimumRange ? 1.0 : smoothstep(0.0, effectiveRange, columnDepth);
	}

	/** Smootherstep fade-out of the layer as the column deepens towards depthRange. */
	float GetDepthWeight(float columnDepth, float depthRange)
	{
		if (!isfinite(columnDepth) || columnDepth < 0.0 || !isfinite(depthRange))
			return 0.0;
		float depth = saturate(columnDepth / max(depthRange, 1.0));
		return 1.0 - depth * depth * depth * (depth * (depth * 6.0 - 15.0) + 10.0);
	}

	/** At most half weight, and only for the share the vanilla refraction fade leaves see-through. */
	float GetCandidateWeight(float shoreWeight, float depthWeight, float strength, float refractionMul, float availability)
	{
		if (!isfinite(refractionMul))
			return 0.0;
		return 0.5 * saturate(shoreWeight) * saturate(depthWeight) * saturate(strength) *
		       (1.0 - saturate(refractionMul)) * saturate(availability);
	}

	bool TryGetProbeOffsets(float2 direction, float radius, out int2 midpoint, out int2 endpoint)
	{
		midpoint = 0;
		endpoint = 0;
		if (!all(isfinite(direction)) || !isfinite(radius) || radius <= 0.0)
			return false;
		endpoint = int2(round(direction * radius));
		midpoint = int2(round(0.5 * float2(endpoint)));
		return any(endpoint != 0) && any(midpoint != 0) && any(midpoint != endpoint);
	}

	/** Whether the view ray to a probe sample crosses the water plane within maximumReach of the shaded surface point. */
	bool IsProbeWithinWorldReach(float3 rayStart, float3 scenePosition, float3 waterSurfacePosition,
		float3 waterPlaneNormal, float maximumReach)
	{
		float3 ray = scenePosition - rayStart;
		float planeRate = dot(ray, waterPlaneNormal);
		if (!isfinite(planeRate) || abs(planeRate) <= MinimumRange)
			return false;
		float planeFraction = dot(waterSurfacePosition - rayStart, waterPlaneNormal) / planeRate;
		if (!isfinite(planeFraction) || planeFraction < 0.0 || planeFraction > 1.0)
			return false;
		float3 planeOffset = rayStart + planeFraction * ray - waterSurfacePosition;
		float distanceSquared = dot(planeOffset, planeOffset);
		return isfinite(distanceSquared) && distanceSquared <= maximumReach * maximumReach;
	}

	float GetConnectedDeepWeight(float midpointColumn, bool endpointValid, float endpointColumn,
		float deepDepth, float transition, float authority)
	{
		if (!isfinite(midpointColumn) || midpointColumn <= 0.0)
			return 0.0;
		float deepestColumn = midpointColumn;
		if (endpointValid && isfinite(endpointColumn))
			deepestColumn = max(deepestColumn, endpointColumn);
		float deepEvidence = transition > MinimumRange ?
		                         smoothstep(max(deepDepth - transition, 0.0), deepDepth, deepestColumn) :
		                         step(deepDepth, deepestColumn);
		return saturate(deepEvidence * authority);
	}

	/** Water column depth under a probe pixel whose view ray meets the water plane within maximumReach. */
	bool TryGetProbeColumn(int2 samplePixel, int2 renderDimensions, float3 waterSurfacePosition,
		float3 waterPlaneNormal, float belowPlaneSign, float maximumReach, out float probeColumn)
	{
		probeColumn = -1.0;
		if (!IsDepthPixelInBounds(samplePixel, renderDimensions))
			return false;

		float rawDepth = DepthTex.Load(int3(samplePixel, 0)).x;
		float2 logicalUV = FrameBuffer::DynamicResolutionParams2.xy * (float2(samplePixel) + 0.5) * VPOSOffset.xy + VPOSOffset.zw;
		float3 scenePosition;
		if (!TryGetScenePosition(logicalUV, rawDepth, scenePosition))
			return false;

		float3 rayStart;
		if (!TryReconstructPosition(logicalUV, 0.0, rayStart) ||
			!IsProbeWithinWorldReach(rayStart, scenePosition, waterSurfacePosition, waterPlaneNormal, maximumReach))
			return false;

		probeColumn = belowPlaneSign * dot(scenePosition - waterSurfacePosition, waterPlaneNormal);
		return isfinite(probeColumn) && probeColumn > 0.0;
	}

	/**
	 * How strongly this shallow pixel is connected to deep water: probes two depth pixels along the
	 * column-depth gradient, ConnectionSearchReach world units out, and measures the water column there.
	 * Confidence fades when that reach needs more screen pixels than the probe can represent.
	 */
	float GetDeepContextWeight(float2 screenPosition, float2 primaryLogicalUV, float primaryRawDepth,
		float3 waterSurfacePosition, float centerColumn, float2 columnGradient, float3 waterSurfaceDx, float3 waterSurfaceDy)
	{
		if (!isfinite(centerColumn) || centerColumn < 0.0 ||
			!all(isfinite(columnGradient)) || !all(isfinite(waterSurfaceDx)) || !all(isfinite(waterSurfaceDy)))
			return 0.0;

		float gradientMagnitude = length(columnGradient);
		if (!isfinite(gradientMagnitude) || gradientMagnitude <= 1e-4)
			return 0.0;

		float2 probeDirection = columnGradient / gradientMagnitude;
		float surfaceUnitsPerPixel = length(probeDirection.x * waterSurfaceDx + probeDirection.y * waterSurfaceDy);
		if (!isfinite(surfaceUnitsPerPixel) || surfaceUnitsPerPixel <= 1e-4)
			return 0.0;

		int2 renderDimensions = GetDepthRenderDimensions();
		float requestedRadiusPixels = ConnectionSearchReach / surfaceUnitsPerPixel;
		float representableRadiusPixels = min(DeepProbeMaxRadiusPixels, length(float2(renderDimensions)));
		if (!isfinite(requestedRadiusPixels) || requestedRadiusPixels < DeepProbeMinRadiusPixels ||
			representableRadiusPixels < DeepProbeMinRadiusPixels)
			return 0.0;

		float probeAuthority = saturate(1.0 - smoothstep(DeepProbeReliableRadiusRatio * representableRadiusPixels,
												  representableRadiusPixels, requestedRadiusPixels));
		if (probeAuthority <= 1e-4)
			return 0.0;

		int2 midpointOffset;
		int2 endpointOffset;
		if (!TryGetProbeOffsets(probeDirection, min(requestedRadiusPixels, representableRadiusPixels), midpointOffset, endpointOffset))
			return 0.0;

		int2 centerPixel = int2(screenPosition);
		if (!IsDepthPixelInBounds(centerPixel, renderDimensions))
			return 0.0;

		float3 centerScenePosition;
		if (!TryGetScenePosition(primaryLogicalUV, primaryRawDepth, centerScenePosition))
			return 0.0;

		float3 waterPlaneNormal = ReflectPlane[0].xyz;
		float waterPlaneNormalLength = length(waterPlaneNormal);
		if (!isfinite(waterPlaneNormalLength) || waterPlaneNormalLength <= 1e-6)
			return 0.0;
		waterPlaneNormal /= waterPlaneNormalLength;

		float centerPlaneOffset = dot(centerScenePosition - waterSurfacePosition, waterPlaneNormal);
		if (!isfinite(centerPlaneOffset) || abs(centerPlaneOffset) <= 1e-4)
			return 0.0;
		float belowPlaneSign = centerPlaneOffset < 0.0 ? -1.0 : 1.0;

		float midpointColumn;
		[branch] if (!TryGetProbeColumn(centerPixel + midpointOffset, renderDimensions, waterSurfacePosition,
						 waterPlaneNormal, belowPlaneSign, ConnectionSearchReach, midpointColumn))
		{
			return 0.0;
		}

		float endpointColumn;
		bool endpointValid = TryGetProbeColumn(centerPixel + endpointOffset, renderDimensions, waterSurfacePosition,
			waterPlaneNormal, belowPlaneSign, ConnectionSearchReach, endpointColumn);

		return GetConnectedDeepWeight(midpointColumn, endpointValid, endpointColumn,
			DeepContextDepth, DeepContextTransition, probeAuthority);
	}
}

#endif  // WATER_SHALLOW_SURFACE_HLSLI
