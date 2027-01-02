#ifndef PHYSICAL_SKY_CLOUD_TEMPORAL_HLSLI
#define PHYSICAL_SKY_CLOUD_TEMPORAL_HLSLI

#include "PhysicalSky/CloudPhase.hlsli"

uint2 CloudPhaseOffset()
{
	return CloudPhaseOffset(VolumetricCloudBuffer[0].cloudFrameIndex);
}

uint CloudTraceStride()
{
	return 4u * CloudTraceScale;
}

uint2 CloudTracePixel(uint2 tid)
{
	return (tid * 4u + CloudPhaseOffset()) * CloudTraceScale;
}

float2 CloudScreenUv(uint2 pixel)
{
	const VolumetricCloudData info = VolumetricCloudBuffer[0];
	return (pixel + 0.5) * info.rcpFrameDim;
}

float3 CloudScreenRay(uint2 pixel)
{
	const float2 uv = CloudScreenUv(pixel);
	const float4 position = mul(FrameBuffer::CameraViewProjInverse, float4(uv * float2(2, -2) + float2(-1, 1), 1, 1));
	return normalize(position.xyz / position.w);
}

#include "PhysicalSky/CloudDispatch.hlsli"

float CloudSceneDeviceDepth(uint2 pixel, uint footprint)
{
	const uint2 origin = (pixel / footprint) * footprint;
	const uint2 maximum = uint2(VolumetricCloudBuffer[0].activeFrameDim) - 1u;
	float depth = 0.0;
	[unroll] for (uint y = 0u; y < footprint; ++y)
		[unroll] for (uint x = 0u; x < footprint; ++x)
			depth = max(depth, TexDepth[min(origin + uint2(x, y), maximum)]);
	return depth;
}

float CloudHistoryBlend(float2 motion)
{
	return saturate((length(motion) - 0.0001) * 2500.0) * 0.5 + 0.5;
}

float3 CloudSampleDisplacement(float3 ray, float4 metadata, float opacity, float4 stormMotion, out float uncertainty, out float projectionDepth)
{
	const VolumetricCloudData info = VolumetricCloudBuffer[0];
	projectionDepth = metadata.x;
	const float cirrusFraction = saturate(metadata.z / max(opacity, 1e-6));
	if (cirrusFraction == 1.0) {
		uncertainty = 0.0;
		return float3(info.cirrusWindDelta, 0);
	}
	const float stormFraction = saturate(stormMotion.w / max(opacity, 1e-6));
	const float height = saturate(metadata.w / max(opacity - metadata.z - stormMotion.w, 1e-6));
	float lowDepth = DecodeCloudDepth(metadata.x);
	float2 projectionWeights = float2(1.0 - cirrusFraction, cirrusFraction);
	if (cirrusFraction > 0.0 && cirrusFraction < 0.99) {
		const float3 planetEye = float3(0, 0, FrameBuffer::CameraPosAdjust.z - info.bottomZ + info.planetRadius);
		const float2 shell = IntersectSpherePair(planetEye, ray, info.planetRadius + info.cirrusAltitude);
		const float cirrusDepth = shell.x >= 0.0 ? shell.x : shell.y;
		if (cirrusDepth > 0.0) {
			lowDepth = max((lowDepth - cirrusFraction * cirrusDepth) / (1.0 - cirrusFraction), 0.0);
			if (lowDepth > 0.0) {
				// Angular motion is proportional to inverse distance.
				projectionWeights /= float2(lowDepth, cirrusDepth);
				const float inverseDepth = projectionWeights.x + projectionWeights.y;
				projectionDepth = EncodeCloudDepth(rcp(inverseDepth));
				projectionWeights /= inverseDepth;
			}
		}
	}
	const float2 position = (FrameBuffer::CameraPosAdjust.xy + ray.xy * lowDepth - info.noiseWindOffset) * GAME_UNIT_TO_M;
	const float2 shearChange = (info.cloudShapeShear - info.previousShapeShear) * smoothstep(0.0, 1.0, height);
	const float2 fieldDelta = CloudPreviousFieldOffset(position, -shearChange * GAME_UNIT_TO_M, info.cloudEvolution);
	float3 lowDisplacement = float3(info.cloudWindDelta - fieldDelta * GAME_UNITS_PER_METER,
		info.cloudEvolutionDelta * (4.0 * height * (1.0 - height)));
	const float localWeight = LocalNdfMotionWeight(FrameBuffer::CameraPosAdjust.xy + ray.xy * lowDepth, height, info);
	const float localMotionUncertainty = length(lowDisplacement) * localWeight;
	lowDisplacement *= 1.0 - localWeight;
	// Ownership comes from nonzero extinction integrated on this ray. A mean
	// depth inside the storm's box says nothing about which clouds were visible.
	const float stormWeight = saturate(stormFraction / max(1.0 - cirrusFraction, 1e-6));
	const float3 stormDisplacement = stormMotion.xyz / max(stormMotion.w, 1e-6);
	const float stormUncertainty = stormWeight * (1.0 - stormWeight) * length(stormDisplacement - lowDisplacement);
	lowDisplacement = lerp(lowDisplacement, stormDisplacement, stormWeight);
	const float2 currentRelativeXY = ray.xy * lowDepth;
	const float2 previousRelativeXY = currentRelativeXY + FrameBuffer::CameraPosAdjust.xy - info.previousCamera.xy - lowDisplacement.xy;
	const float previousRadius = info.noisePadding.x > 0.0 ? info.noisePadding.x : info.cloudCurvatureRadius;
	const float curvatureDisplacement = (1.0 - stormWeight) *
	                                    (dot(previousRelativeXY - currentRelativeXY, previousRelativeXY + currentRelativeXY) / info.cloudCurvatureRadius +
											dot(previousRelativeXY, previousRelativeXY) / previousRadius * ((info.cloudCurvatureRadius - previousRadius) / info.cloudCurvatureRadius));
	lowDisplacement.z += curvatureDisplacement;
	const float3 highDisplacement = float3(info.cirrusWindDelta, 0);
	const float3 disagreement = lowDisplacement - highDisplacement;
	const float transverseDisagreement = length(disagreement - ray * dot(disagreement, ray));
	uncertainty = (1.0 - cirrusFraction) * ((1.0 - stormWeight) * (abs(info.cloudEvolutionDelta) + length(shearChange) * 60.0 + localMotionUncertainty) + abs(curvatureDisplacement) + stormUncertainty) +
	              cirrusFraction * (1.0 - cirrusFraction) * transverseDisagreement;
	return lowDisplacement * projectionWeights.x + highDisplacement * projectionWeights.y;
}

float CloudEvolutionBlend(float uncertainty, float depth, float pixelsPerRadian)
{
	const float cycleError = uncertainty * pixelsPerRadian * 16.0 / max(DecodeCloudDepth(depth), 1.0);
	return saturate(cycleError - 0.5) * 0.5;
}

float BlendCloudTransmittance(float previous, float current, float weight)
{
	precise float value = previous + (current - previous) * weight;
	return clamp(value, min(previous, current), max(previous, current));
}

struct CloudTemporalSample
{
	// Half-float opacity cannot retain vanishing transmission.
	float transmittance;
	float4 color;
	float4 metadata;
	float2 lightning;
};

CloudTemporalSample ReconstructCloudSamples(float transmittances[4], float4 colors[4], float4 metadata[4], float2 masks[4], float2 fraction, bool reweightEmpty)
{
	float4 weights = float4((1.0 - fraction.x) * (1.0 - fraction.y), fraction.x * (1.0 - fraction.y),
		(1.0 - fraction.x) * fraction.y, fraction.x * fraction.y);
	if (reweightEmpty) {
		[unroll] for (uint i = 0u; i < 4u; ++i)
			weights[i] = transmittances[i] == 1.0 ? 0.01 : weights[i];
		weights /= dot(weights, float4(1, 1, 1, 1));
	}
	CloudTemporalSample result = (CloudTemporalSample)0;
	float weightSum = 0.0;
	float2 transmittanceRange = float2(1, 0);
	[unroll] for (uint i = 0u; i < 4u; ++i)
	{
		transmittanceRange = float2(min(transmittanceRange.x, transmittances[i]), max(transmittanceRange.y, transmittances[i]));
		result.transmittance += transmittances[i] * weights[i];
		weightSum += weights[i];
		result.color += colors[i] * weights[i];
		result.metadata += metadata[i] * weights[i];
		result.lightning += masks[i] * weights[i];
	}
	result.transmittance = clamp(result.transmittance / weightSum, transmittanceRange.x, transmittanceRange.y);
	return result;
}

CloudTemporalSample ReconstructCloud(Texture2D<float> transmittance, Texture2D<float4> color, Texture2D<float4> depth, Texture2D<float2> mask,
	float2 position, int2 maximum, bool reweightEmpty)
{
	if (!reweightEmpty) {
		uint2 dimensions;
		transmittance.GetDimensions(dimensions.x, dimensions.y);
		const float2 uv = (clamp(position, 0.0, float2(maximum)) + 0.5) / float2(dimensions);
		CloudTemporalSample result;
		result.transmittance = transmittance.SampleLevel(TransmittanceSampler, uv, 0);
		result.color = color.SampleLevel(TransmittanceSampler, uv, 0);
		result.metadata = depth.SampleLevel(TransmittanceSampler, uv, 0);
		result.lightning = mask.SampleLevel(TransmittanceSampler, uv, 0);
		return result;
	}
	const int2 base = int2(floor(position));
	float transmittances[4];
	float4 colors[4];
	float4 metadata[4];
	float2 masks[4];
	[unroll] for (uint i = 0u; i < 4u; ++i)
	{
		const int2 pixel = clamp(base + int2(i & 1u, i >> 1u), 0, maximum);
		transmittances[i] = transmittance[pixel];
		colors[i] = color[pixel];
		metadata[i] = depth[pixel];
		masks[i] = mask[pixel];
	}
	return ReconstructCloudSamples(transmittances, colors, metadata, masks, saturate(position - floor(position)), reweightEmpty);
}

/**
 * @brief Whether a cloudy history survives a trace footprint with no depth-matched sample.
 * @return True if a footprint trace saw cloud, or if every footprint trace stopped at
 *         geometry nearer than sceneDepth and so could not see the clouds behind it.
 */
bool CloudFootprintKeepsHistory(float2 position, float sceneDepth, int2 maximum)
{
	const int2 base = int2(floor(position));
	float opacity = 0.0;
	bool allNearer = true;
	[unroll] for (uint i = 0u; i < 4u; ++i)
	{
		const int2 pixel = clamp(base + int2(i & 1u, i >> 1u), 0, maximum);
		opacity = max(opacity, TexVolLowLum[pixel].a);
		allNearer = allNearer && TexVolLowAux[pixel].y < sceneDepth - 0.064;
	}
	return opacity > 0.0 || allNearer;
}

/** @brief Trace texels searched beyond the bilinear 2x2 when none of it matches the pixel's scene depth. CloudSurfaceMatches is written for 2. */
static const int CloudSurfaceSearchRadius = 2;

/** @brief Running sums over the depth-matched trace samples around one full-resolution pixel. */
struct CloudSurfaceAccumulator
{
	CloudTemporalSample result;
	CloudTemporalSample nearest;
	float4 stormMotion;
	float4 nearestStormMotion;
	float2 depthRange;
	float4 sampleMinimum;
	float4 sampleMaximum;
	float nearestDistance;
	float weightSum;
	float motionDepthSum;
	float motionWeightSum;
	bool found;
};

/** @brief Adds one trace sample when its scene depth matches; empty rays get a token weight. */
void AccumulateCloudSurface(inout CloudSurfaceAccumulator accumulator, int2 pixel, float2 position, float sceneDepth, float spatialWeight)
{
	const float4 metadata = TexVolLowAux[pixel];
	if (abs(metadata.y - sceneDepth) > 0.064)
		return;
	const float4 color = TexVolLowLum[pixel];
	const float transmittance = TexVolLowTr[pixel];
	const float2 lightning = TexLightningTrace[pixel];
	const float4 stormMotion = TexVolLowStormMotion[pixel];
	accumulator.depthRange = float2(min(accumulator.depthRange.x, metadata.x), max(accumulator.depthRange.y, metadata.x));
	accumulator.sampleMinimum = min(accumulator.sampleMinimum, float4(color.rgb, transmittance));
	accumulator.sampleMaximum = max(accumulator.sampleMaximum, float4(color.rgb, transmittance));
	const float weight = transmittance == 1.0 ? 0.01 : spatialWeight;
	accumulator.result.transmittance += transmittance * weight;
	accumulator.result.color += color * weight;
	accumulator.result.metadata += metadata * weight;
	accumulator.result.lightning += lightning * weight;
	accumulator.stormMotion += stormMotion * weight;
	accumulator.weightSum += weight;
	const float motionWeight = color.a * weight;
	accumulator.motionDepthSum += metadata.x * motionWeight;
	accumulator.motionWeightSum += motionWeight;
	const float2 offset = float2(pixel) - position;
	const float distance = dot(offset, offset);
	if (!accumulator.found || distance < accumulator.nearestDistance) {
		accumulator.nearest.transmittance = transmittance;
		accumulator.nearest.color = color;
		accumulator.nearest.metadata = metadata;
		accumulator.nearest.lightning = lightning;
		accumulator.nearestStormMotion = stormMotion;
		accumulator.nearestDistance = distance;
	}
	accumulator.found = true;
}

/** @brief One bit per texel of the wide search, row by row: set where its scene depth matches, or may match at the frame's edge. */
uint2 CloudSurfaceMatches(int2 first, float sceneDepth, int2 maximum)
{
	// The clamped texels at the edge repeat, which a gather doesn't show: leave the test of all 36 to the caller.
	const int2 room = min(first, maximum - 5 - first);
	if (min(room.x, room.y) < 0)
		return uint2(0x3ffffu, 0x3ffffu);
	uint2 dimensions;
	TexVolLowAux.GetDimensions(dimensions.x, dimensions.y);
	uint2 matches = 0u;
	[unroll] for (uint i = 0u; i < 9u; ++i)
	{
		const uint2 quad = uint2(i % 3u, i / 3u) * 2u;
		const float4 depths = TexVolLowAux.GatherGreen(TransmittanceSampler, float2(first + int2(quad) + 1) / dimensions);
		const uint4 match = uint4(abs(depths - sceneDepth) <= 0.064);
		// Gather order: (0,1), (1,1), (1,0), (0,0). A row has six bits, and each half of the mask three rows.
		const uint upper = (match.w | match.z << 1u) << quad.x, lower = (match.x | match.y << 1u) << quad.x;
		const uint row = quad.y;
		matches += uint2(row < 3u ? upper << (row * 6u) : 0u, row < 3u ? 0u : upper << ((row - 3u) * 6u));
		matches += uint2(row + 1u < 3u ? lower << ((row + 1u) * 6u) : 0u, row + 1u < 3u ? 0u : lower << ((row - 2u) * 6u));
	}
	return matches;
}

bool ReconstructCloudSurface(float2 position, float sceneDepth, out CloudTemporalSample result,
	out float2 depthRange, out float4 sampleMinimum, out float4 sampleMaximum, out float motionDepth, out float4 stormMotion)
{
	const int2 base = int2(floor(position));
	const float2 fraction = saturate(position - floor(position));
	const int2 maximum = int2(VolumetricCloudBuffer[0].lowFrameDim) - 1;
	CloudSurfaceAccumulator accumulator = (CloudSurfaceAccumulator)0;
	accumulator.depthRange = float2(asfloat(0x7f7fffffu), 0);
	accumulator.sampleMinimum = float4(asfloat(0x7f7fffffu).xxx, 1);
	[unroll] for (uint i = 0u; i < 4u; ++i)
		AccumulateCloudSurface(accumulator, clamp(base + int2(i & 1u, i >> 1u), 0, maximum), position, sceneDepth,
			((i & 1u) != 0u ? fraction.x : 1.0 - fraction.x) * (i >= 2u ? fraction.y : 1.0 - fraction.y));
	// Sky gaps in foliage often have only foreground traces nearby, whose rays stop before the clouds behind.
	// Few of the searches find anything, so gathered depths pick the texels worth the full reads.
	[branch] if (!accumulator.found)
	{
		const int2 first = base - CloudSurfaceSearchRadius;
		uint2 matches = CloudSurfaceMatches(first, sceneDepth, maximum);
		[loop] while (any(matches != 0u))
		{
			const uint part = matches.x != 0u ? 0u : 1u;
			const uint bit = firstbitlow(part == 0u ? matches.x : matches.y);
			matches &= part == 0u ? uint2(~(1u << bit), ~0u) : uint2(~0u, ~(1u << bit));
			const int2 pixel = clamp(first + int2(bit % 6u, bit / 6u + part * 3u), 0, maximum);
			const float2 offset = float2(pixel) - position;
			AccumulateCloudSurface(accumulator, pixel, position, sceneDepth, rcp(1.0 + dot(offset, offset)));
		}
	}
	result = accumulator.result;
	stormMotion = accumulator.stormMotion;
	depthRange = accumulator.depthRange;
	sampleMinimum = accumulator.sampleMinimum;
	sampleMaximum = accumulator.sampleMaximum;
	if (accumulator.weightSum > 0.0) {
		result.transmittance = clamp(result.transmittance / accumulator.weightSum, sampleMinimum.w, sampleMaximum.w);
		result.color /= accumulator.weightSum;
		result.metadata /= accumulator.weightSum;
		result.lightning /= accumulator.weightSum;
		stormMotion /= accumulator.weightSum;
	} else {
		result = accumulator.nearest;
		stormMotion = accumulator.nearestStormMotion;
	}
	// Empty rays carry boundary distances rather than cloud motion.
	motionDepth = accumulator.motionWeightSum > 0.0 ? accumulator.motionDepthSum / accumulator.motionWeightSum : result.metadata.x;
	return accumulator.found;
}

float3 RebaseCloudHistoryDepth(inout CloudTemporalSample history, float3 direction, float3 previousPosition, float3 cameraDelta)
{
	// History stores a distance from its own camera.
	const float3 position = previousPosition * (DecodeCloudDepth(history.metadata.x) / max(length(previousPosition), 1e-6)) - cameraDelta;
	history.metadata.x = EncodeCloudDepth(max(dot(position, direction), 0.0));
	return position;
}

void ResolveCloudHistoryVisibility(inout CloudTemporalSample history, CloudTemporalSample current,
	float2 depthRange, float4 sampleMinimum, float4 sampleMaximum, float3 historyPosition, float2 currentUv, float minimumConfidence)
{
	const float4 clip = mul(FrameBuffer::CameraViewProj, float4(historyPosition, 1));
	float confidence = 1.0;
	if (clip.w > 0.0) {
		const float2 historyUv = clip.xy / clip.w * float2(0.5, -0.5) + 0.5;
		const float cycleDisplacement = length((historyUv - currentUv) * VolumetricCloudBuffer[0].activeFrameDim) * 16.0;
		confidence = max(smoothstep(0.0, 0.5, cycleDisplacement), minimumConfidence);
	}
	const float depthTolerance = EncodeCloudDepth(CloudViewStep(DecodeCloudDepth(depthRange.y), 0.0));
	const bool depthValid = history.metadata.x >= depthRange.x - depthTolerance && history.metadata.x <= depthRange.y + depthTolerance;
	const float4 currentValue = float4(current.color.rgb, current.transmittance);
	const float4 difference = float4(history.color.rgb, history.transmittance) - currentValue;
	const float4 extent = max(lerp(currentValue - sampleMinimum, sampleMaximum - currentValue, step(0.0, difference)), 0.0);
	const float4 ratio = select(abs(difference) > 1e-6, extent / max(abs(difference), 1e-6), 1.0);
	const float clippedWeight = depthValid ? saturate(min(min(ratio.x, ratio.y), min(ratio.z, ratio.w))) : 0.0;
	const float historyWeight = lerp(1.0, clippedWeight, confidence);
	// Clip along the current-to-history segment: premultiplied radiance and
	// transmission retain the same mixture. Equal opacity does not make an old
	// foreground cloud valid behind its newly exposed background.
	history.transmittance = BlendCloudTransmittance(current.transmittance, history.transmittance, historyWeight);
	history.color = lerp(current.color, history.color, historyWeight);
	history.metadata = lerp(current.metadata, history.metadata, historyWeight);
	history.lightning = lerp(current.lightning, history.lightning, historyWeight);
}

float4 LoadCloudBoundary(uint2 pixel, float3 ray)
{
	const float4 rect = VolumetricCloudBuffer[0].ndfBoundaryRect;
	const float2 camera = FrameBuffer::CameraPosAdjust.xy;
	const float empty = asfloat(0x7f7fffffu);
	const float exitX = abs(ray.x) > 1e-8 ? ((ray.x > 0.0 ? rect.z : rect.x) - camera.x) / ray.x : empty;
	const float exitY = abs(ray.y) > 1e-8 ? ((ray.y > 0.0 ? rect.w : rect.y) - camera.y) / ray.y : empty;
	const float3 depths = TexCloudBoundary.Load(int3(pixel, 0)).xyz;
	const float viewCosine = max(abs(mul(FrameBuffer::CameraView, float4(ray, 0)).z), 1e-6);
	return float4(depths.x != empty ? DecodeCloudDepth(depths.x) / viewCosine : 0.0,
		DecodeCloudDepth(-depths.y) / viewCosine,
		depths.z != empty ? DecodeCloudDepth(depths.z) / viewCosine : 0.0,
		max(min(exitX, exitY), 0.0));
}

#ifdef CLOUD_MAIN_DISPATCH
// ORG: the CloudDispatch latch (Volumetrics.cs.hlsl's push block).
ORG_GLOBAL_LATCH_BEGIN(CloudDispatchData, CloudDispatch, 3)
uint4 StormScreenRect;
ORG_GLOBAL_LATCH_END(CloudDispatchData, CloudDispatch, 3)
static uint4 StormScreenRect = CloudDispatch.StormScreenRect;
#endif

#if defined(CLOUD_MAIN_DISPATCH) && defined(SINGLE_CLOUD_STORM)
#	define CLOUD_MAIN_THREADS 16, 8, 1
#elif defined(CLOUD_MAIN_DISPATCH) && defined(VOLCANIC_STORMS_ONLY)
#	define CLOUD_MAIN_THREADS 16, 4, 1
#elif defined(CLOUD_MAIN_DISPATCH) && defined(NO_CLOUD_STORMS)
#	define CLOUD_MAIN_THREADS 8, 4, 1
#else
#	define CLOUD_MAIN_THREADS 8, 8, 1
#endif
[numthreads(CLOUD_MAIN_THREADS)] void main(uint2 tid : SV_DispatchThreadID) {
#ifdef CLOUD_MAIN_DISPATCH
#	if defined(NO_CLOUD_STORMS) && !defined(CLOUD_VOXELS)
	[branch] if (all(tid >= StormScreenRect.xy) && all(tid < StormScreenRect.zw))
	{
		if (TexStormTiles[tid / 8u] != 0u)
			return;
	}
#	else
	tid += StormScreenRect.xy;
	// One test: an early return behind an || of equality tests miscompiles on AMD RDNA2. Tiles hold 0 or 1.
	if (min(uint(all(tid < StormScreenRect.zw)), TexStormTiles[tid / 8u]) == 0u)
		return;
#	endif
#endif
	const VolumetricCloudData info = VolumetricCloudBuffer[0];
	if (any(tid >= uint2(info.lowFrameDim)))
		return;
	const uint2 pixel = CloudTracePixel(tid);
	const float3 ray = CloudScreenRay(pixel);
	// This ray belongs to the checkerboard phase pixel, not the farthest
	// surface in its 4x4 tile. A sky neighbour must not expose clouds behind terrain.
	const float deviceDepth = CloudSceneDeviceDepth(pixel, 1u);
	const float linearDepth = SharedData::GetScreenDepth(deviceDepth);
	const float sceneDistance = deviceDepth >= 1.0 - 1e-6 ? 0.0 :
	                                                        linearDepth / max(abs(mul(FrameBuffer::CameraView, float4(ray, 0)).z), 1e-6);
	const float3 eye = FrameBuffer::CameraPosAdjust.xyz - float3(0, 0, info.bottomZ);
	const float2 jitter = float2(CloudTemporalMarchHash(pixel, info.cloudFrameIndex), CloudSpatialMarchHash(pixel));
	const VolumetricCloudResult result = RenderVolumetricCloudRay(ray, eye, sceneDistance, jitter, 0.0, LoadCloudBoundary(tid, ray), 0.0);
	RWTexTr[tid] = result.transmittance.x;
	RWTexLum[tid] = float4(min(result.lum, 65504.0), 1.0 - result.transmittance.x);
	RWStormMotion[tid] = result.stormMotion;
	RWTexAux[tid] = float4(EncodeCloudDepth(result.cloud_depth), EncodeCloudDepth(linearDepth), result.motionMetadata * (1.0 - result.transmittance.x));
	RWLightningMask[tid] = min(result.lightning, 65504.0);
}

void StoreUpperCloudPixel(VolumetricCloudResult upper, uint2 tid)
{
	float transmission = TexVolLowTr[tid];
	float4 color = TexVolLowLum[tid], metadata = TexVolLowAux[tid], motion = TexVolLowStormMotion[tid];
	float2 lightning = TexLightningTrace[tid];
	CompositeUpperCloud(upper, transmission, color, metadata, motion, lightning);
	RWTexTr[tid] = transmission;
	RWTexLum[tid] = color;
	RWTexAux[tid] = metadata;
	RWStormMotion[tid] = motion;
	RWLightningMask[tid] = lightning;
}

void RenderUpperViewPixel(uint2 tid)
{
	const VolumetricCloudData info = VolumetricCloudBuffer[0];
	if (any(tid >= uint2(info.lowFrameDim)))
		return;
	const uint2 pixel = CloudTracePixel(tid);
	const float3 direction = CloudScreenRay(pixel);
	const float deviceDepth = CloudSceneDeviceDepth(pixel, 1u);
	const float sceneDistance = deviceDepth >= 1.0 - 1e-6 ? 0.0 : SharedData::GetScreenDepth(deviceDepth) / max(abs(mul(FrameBuffer::CameraView, float4(direction, 0)).z), 1e-6);
	const float3 eye = FrameBuffer::CameraPosAdjust.xyz - float3(0, 0, info.bottomZ);
	// Integrate middle segments deterministically; the checkerboard already
	// moves the view ray. Filter noise by the screen footprint, not march length.
	const float2 pixelFootprint = 2.0 / max(abs(float2(FrameBuffer::CameraProjUnjittered[0][0], FrameBuffer::CameraProjUnjittered[1][1])) * info.activeFrameDim, 1.0);
	const VolumetricCloudResult upper = RenderUpperCloudRay(direction, eye, sceneDistance, CloudSpatialMarchHash(pixel), max(pixelFootprint.x, pixelFootprint.y) * CloudTraceScale);
	StoreUpperCloudPixel(upper, tid);
}

[numthreads(8, 8, 1)] void renderUpperView(uint2 tid : SV_DispatchThreadID) {
	RenderUpperViewPixel(tid);
}

#include "PhysicalSky/UpperCloudTiles.hlsli"

	[numthreads(8, 8, 1)] void reproject(uint2 pixel : SV_DispatchThreadID)
{
	const VolumetricCloudData info = VolumetricCloudBuffer[0];
	if (any(pixel >= uint2(info.activeFrameDim)))
		return;
	const float2 uv = CloudScreenUv(pixel);
	const float sceneDepth = EncodeCloudDepth(SharedData::GetScreenDepth(CloudSceneDeviceDepth(pixel, 1u)));
	const uint2 tracePixel = pixel >> (CloudTraceScale + 1u);
	const float2 currentPosition = (float2(pixel) - CloudPhaseOffset() * CloudTraceScale) * (CloudTraceScale == 1u ? 0.25 : 0.125);
	const int2 traceMaximum = int2(info.lowFrameDim) - 1;
	CloudTemporalSample current;
	float2 currentDepthRange;
	float4 currentMinimum, currentMaximum;
	float motionDepth;
	float4 stormMotion;
#ifdef CLOUD_FAST_RECONSTRUCTION
	uint2 traceDimensions;
	TexVolLowAux.GetDimensions(traceDimensions.x, traceDimensions.y);
	const float2 tracePosition = clamp(currentPosition, 0.0, float2(traceMaximum));
	const float2 traceUv = (tracePosition + 0.5) / traceDimensions;
	CloudTemporalSample spatial;
	spatial.transmittance = TexVolLowTr.SampleLevel(TransmittanceSampler, traceUv, 0);
	spatial.color = TexVolLowLum.SampleLevel(TransmittanceSampler, traceUv, 0);
	spatial.metadata = TexVolLowAux.SampleLevel(TransmittanceSampler, traceUv, 0);
	spatial.lightning = TexLightningTrace.SampleLevel(TransmittanceSampler, traceUv, 0);
	const float4 spatialStormMotion = TexVolLowStormMotion.SampleLevel(TransmittanceSampler, traceUv, 0);
	const float4 background = TexVolLowAux.GatherGreen(TransmittanceSampler, traceUv);
	bool currentValid = all(abs(background - sceneDepth) <= 0.064);
	current = spatial;
	motionDepth = spatial.metadata.x;
	// Empty rays carry the distance to the edge of the cloud volume, often far nearer than the clouds. Filtered into the
	// depth, it would move the sky beside a cloud too fast and drag the cloud's history out over it.
	[branch] if (spatial.color.a > 0.0)
	{
		const float2 fraction = frac(tracePosition);
		// Gather order: (0,1), (1,1), (1,0), (0,0).
		const float4 weights = TexVolLowLum.GatherAlpha(TransmittanceSampler, traceUv) *
		                       float4((1.0 - fraction.x) * fraction.y, fraction.x * fraction.y, fraction.x * (1.0 - fraction.y), (1.0 - fraction.x) * (1.0 - fraction.y));
		const float weightSum = dot(weights, float4(1, 1, 1, 1));
		if (weightSum > 0.0)
			motionDepth = dot(TexVolLowAux.GatherRed(TransmittanceSampler, traceUv), weights) / weightSum;
	}
	const float spatialMotionDepth = motionDepth;
	stormMotion = spatialStormMotion;
	// Most sky pixels can use hardware bilinear filtering. At a depth edge
	// keep the same per-tap rejection as the higher quality path.
	[branch] if (!currentValid)
		currentValid = ReconstructCloudSurface(currentPosition, sceneDepth, current,
			currentDepthRange, currentMinimum, currentMaximum, motionDepth, stormMotion);
#else
	const bool currentValid = ReconstructCloudSurface(currentPosition, sceneDepth, current,
		currentDepthRange, currentMinimum, currentMaximum, motionDepth, stormMotion);
#endif
	float4 motionMetadata;
	float motionOpacity;
	if (currentValid) {
		motionMetadata = current.metadata;
		motionMetadata.x = motionDepth;
		motionOpacity = current.color.a;
	} else {
#ifdef CLOUD_FAST_RECONSTRUCTION
		motionMetadata = spatial.metadata;
		motionMetadata.x = spatialMotionDepth;
		motionOpacity = spatial.color.a;
		stormMotion = spatialStormMotion;
#else
		uint2 traceDimensions;
		TexVolLowAux.GetDimensions(traceDimensions.x, traceDimensions.y);
		const float2 traceUv = (clamp(currentPosition, 0.0, float2(traceMaximum)) + 0.5) / traceDimensions;
		motionMetadata = TexVolLowAux.SampleLevel(TransmittanceSampler, traceUv, 0);
		motionOpacity = TexVolLowLum.SampleLevel(TransmittanceSampler, traceUv, 0).a;
		stormMotion = TexVolLowStormMotion.SampleLevel(TransmittanceSampler, traceUv, 0);
#endif
	}
	const float3 ray = CloudScreenRay(pixel);
	float uncertainty, depth;
	const float3 displacement = CloudSampleDisplacement(ray, motionMetadata, motionOpacity, stormMotion, uncertainty, depth);
	const float viewCosine = abs(mul(FrameBuffer::CameraView, float4(ray, 0)).z);
#ifdef CLOUD_FAST_RECONSTRUCTION
	const float evolutionBlend = info.noisePadding.y;
#else
	const float2 projectionScale = abs(float2(FrameBuffer::CameraProjUnjittered[0][0], FrameBuffer::CameraProjUnjittered[1][1])) * info.activeFrameDim * 0.5;
	const float evolutionBlend = max(info.noisePadding.y, CloudEvolutionBlend(uncertainty, depth, max(projectionScale.x, projectionScale.y) / max(viewCosine * viewCosine, 1e-4)));
#endif
	const float3 cameraDelta = FrameBuffer::CameraPosAdjust.xyz - info.previousCamera - displacement;
	const float3 previousPosition = ray * DecodeCloudDepth(depth) + cameraDelta;
	const float4 clip = mul(info.previousViewProj, float4(previousPosition, 1));
	const float2 previousUv = clip.xy / clip.w * float2(0.5, -0.5) + 0.5;
	CloudTemporalSample result = (CloudTemporalSample)0;
	bool useHistory = info.historyValid != 0u && all(info.previousFrameDim > 0.0) && clip.w > 0.0 && all(previousUv == saturate(previousUv));
	if (useHistory) {
		result = ReconstructCloud(TexVolHistoryTr, TexVolHistoryLum, TexVolHistoryAux, TexLightningHistory,
			previousUv * info.previousFrameDim - 0.5, int2(info.previousFrameDim) - 1, false);
		const float3 historyPosition = RebaseCloudHistoryDepth(result, ray, previousPosition, cameraDelta);
		const bool tracedPhase = all(((pixel >> (CloudTraceScale - 1u)) & 3u) == CloudPhaseOffset());
		const bool traced = tracedPhase && (CloudTraceScale == 1u || abs(TexVolLowAux[tracePixel].y - sceneDepth) <= 0.064);
		const bool historyMatches = abs(sceneDepth - result.metadata.y) <= 0.064;
		// The traced phase supplies its own current surface sample, so it keeps a
		// history from another surface only to replace it with that sample below.
		useHistory = traced || historyMatches;
#ifdef CLOUD_FAST_RECONSTRUCTION
		// Every ray around this pixel saw clear sky, so cloud in a moving history has left it.
		[branch] if (useHistory && currentValid && current.color.a == 0.0 && result.color.a > 0.0 && any(cameraDelta != 0.0))
		{
			const float4 clearSky = float4(current.color.rgb, current.transmittance);
			ResolveCloudHistoryVisibility(result, current, current.metadata.xx, clearSky, clearSky, historyPosition, uv, 0.0);
		}
#else
		// Sparse phase neighbours are not a visibility change in a static medium.
		// Keep their changing bounds from overwriting the other 15 history phases.
		float localRotationConfidence = 0.0;
		[branch] if (info.voxelCount > 0u && stormMotion.w > 0.0)
		{
			// A static local volume has no wind displacement. Pure camera rotation
			// also has no depth-reprojection residual, but moves its sharp silhouette
			// across history texels. Include that motion without including TAA jitter.
			const float4 currentDirection = mul(FrameBuffer::CameraViewProjUnjittered, float4(ray, 0));
			const float4 previousDirection = mul(FrameBuffer::CameraPreviousViewProjUnjittered, float4(ray, 0));
			if (currentDirection.w > 0.0 && previousDirection.w > 0.0) {
				const float2 rotationPixels = (previousDirection.xy / previousDirection.w - currentDirection.xy / currentDirection.w) * (0.5 * info.activeFrameDim);
				localRotationConfidence = smoothstep(0.0, 0.5, length(rotationPixels)) * saturate(stormMotion.w / max(motionOpacity, 1e-6));
			}
		}
		if (useHistory && currentValid && (any(cameraDelta != 0.0) || evolutionBlend > 0.0 || localRotationConfidence > 0.0))
			ResolveCloudHistoryVisibility(result, current, currentDepthRange, currentMinimum, currentMaximum, historyPosition, uv, max(evolutionBlend * 2.0, localRotationConfidence));
#endif
		if (useHistory && traced) {
			// History from a nearer surface (a leaf that has since moved) ended its
			// rays before the clouds. Blending it in would leave a cloud-free hole
			// that only fades as the other checkerboard phases come round.
			const float weight = historyMatches ? max(CloudHistoryBlend(previousUv - uv), evolutionBlend * 2.0) : 1.0;
			result.transmittance = BlendCloudTransmittance(result.transmittance, TexVolLowTr[tracePixel], weight);
			result.color = lerp(result.color, TexVolLowLum[tracePixel], weight);
			result.metadata = lerp(result.metadata, TexVolLowAux[tracePixel], weight);
			result.lightning = lerp(result.lightning, TexLightningTrace[tracePixel], weight);
		}
		if (useHistory && currentValid && evolutionBlend > 0.0 && !traced) {
			result.transmittance = BlendCloudTransmittance(result.transmittance, current.transmittance, evolutionBlend);
			result.color = lerp(result.color, current.color, evolutionBlend);
			result.metadata = lerp(result.metadata, current.metadata, evolutionBlend);
			result.lightning = lerp(result.lightning, current.lightning, evolutionBlend);
		}
		// Without a depth-matched sample, an empty footprint clears the history's
		// cloud only if its rays reached at least this pixel's depth. Rays stopped
		// by nearer geometry, such as the leaves around a sky gap, say nothing
		// about the clouds behind it.
		if (useHistory && result.color.a > 0.0 && !currentValid)
#ifdef CLOUD_FAST_RECONSTRUCTION
			useHistory = spatial.color.a > 0.0 || all(background < sceneDepth - 0.064);
#else
			useHistory = CloudFootprintKeepsHistory(currentPosition, sceneDepth, traceMaximum);
#endif
	}
	if (!useHistory) {
		if (currentValid)
			result = current;
		else {
			// Rejected history still reconstructs the current cloud.
			// A different background depth does not imply an empty foreground volume.
#ifdef CLOUD_FAST_RECONSTRUCTION
			result = spatial;
#else
			result = ReconstructCloud(TexVolLowTr, TexVolLowLum, TexVolLowAux, TexLightningTrace, currentPosition, traceMaximum, true);
#endif
		}
	}
	// A coarse ray can see around terrain that covers this output pixel.
	if (CloudTraceScale > 1u && result.color.a > 0.0 && result.metadata.x * viewCosine > sceneDepth + 0.064) {
		result = (CloudTemporalSample)0;
		result.transmittance = 1.0;
		result.metadata.y = sceneDepth;
	}
	if (useHistory || currentValid)
		result.metadata.y = sceneDepth;
	RWTexTr[pixel] = saturate(result.transmittance);
	RWTexLum[pixel] = float4(clamp(result.color.rgb, 0.0, 65504.0), saturate(result.color.a));
	RWTexAux[pixel] = result.metadata;
	// A new source invalidates only its mask, not the cloud's color history. Without a source the masks may be one texel.
	if (Lightning::HasAnySource())
		RWLightningMask[pixel] = Lightning::ResolveMasks(result.lightning, currentValid ? current.lightning : float2(0, 0));
}

float3 CloudCubeDirection(float2 pixel, uint face, uint size)
{
	const float2 uv = (pixel + 0.5) / size * float2(2, -2) + float2(-1, 1);
	float3 direction;
	switch (face) {
	case 0:
		direction = float3(1, uv.y, -uv.x);
		break;
	case 1:
		direction = float3(-1, uv.y, uv.x);
		break;
	case 2:
		direction = float3(uv.x, 1, -uv.y);
		break;
	case 3:
		direction = float3(uv.x, -1, uv.y);
		break;
	case 4:
		direction = float3(uv.x, uv.y, 1);
		break;
	default:
		direction = float3(-uv.x, uv.y, -1);
		break;
	}
	return normalize(direction);
}

CloudTemporalSample ReconstructCloudCube(TextureCube<float> transmittance, TextureCube<float4> color, TextureCube<float4> depth, TextureCube<float2> mask,
	float2 position, uint face, uint size, bool reweightEmpty)
{
	if (!reweightEmpty) {
		const float3 direction = CloudCubeDirection(clamp(position, 0.0, float(size - 1u)), face, size);
		CloudTemporalSample result;
		result.transmittance = transmittance.SampleLevel(TransmittanceSampler, direction, 0);
		result.color = color.SampleLevel(TransmittanceSampler, direction, 0);
		result.metadata = depth.SampleLevel(TransmittanceSampler, direction, 0);
		result.lightning = mask.SampleLevel(TransmittanceSampler, direction, 0);
		return result;
	}
	const float2 base = floor(position);
	float transmittances[4];
	float4 colors[4];
	float4 metadata[4];
	float2 masks[4];
	[unroll] for (uint i = 0u; i < 4u; ++i)
	{
		const float2 pixel = clamp(base + float2(i & 1u, i >> 1u), 0.0, float(size - 1u));
		const float3 direction = CloudCubeDirection(pixel, face, size);
		transmittances[i] = transmittance.SampleLevel(TransmittanceSampler, direction, 0);
		colors[i] = color.SampleLevel(TransmittanceSampler, direction, 0);
		metadata[i] = depth.SampleLevel(TransmittanceSampler, direction, 0);
		masks[i] = mask.SampleLevel(TransmittanceSampler, direction, 0);
	}
	return ReconstructCloudSamples(transmittances, colors, metadata, masks, saturate(position - base), reweightEmpty);
}

bool CloudFootprintHasCloud(TextureCube<float4> color, float2 position, uint face, uint size)
{
	const float2 base = floor(position);
	float opacity = 0.0;
	[unroll] for (uint i = 0u; i < 4u; ++i)
	{
		const float2 pixel = clamp(base + float2(i & 1u, i >> 1u), 0.0, float(size - 1u));
		opacity = max(opacity, color.SampleLevel(TransmittanceSampler, CloudCubeDirection(pixel, face, size), 0).a);
	}
	return opacity > 0.0;
}

float2 CloudCubePosition(float3 direction, uint face)
{
	float2 position;
	float depth;
	switch (face) {
	case 0:
		position = float2(-direction.z, direction.y);
		depth = direction.x;
		break;
	case 1:
		position = float2(direction.z, direction.y);
		depth = -direction.x;
		break;
	case 2:
		position = float2(direction.x, -direction.z);
		depth = direction.y;
		break;
	case 3:
		position = float2(direction.x, direction.z);
		depth = -direction.y;
		break;
	case 4:
		position = direction.xy;
		depth = direction.z;
		break;
	default:
		position = float2(-direction.x, direction.y);
		depth = -direction.z;
		break;
	}
	position *= (depth >= 0.0 ? 1.0 : -1.0) / max(abs(depth), 1e-6);
	return position * float2(0.5, -0.5) + 0.5;
}

#include "PhysicalSky/CloudReflection.hlsli"

[numthreads(8, 8, 1)] void reprojectCubemap(uint3 tid : SV_DispatchThreadID) {
	uint3 dims;
	RWTexCubeTr.GetDimensions(dims.x, dims.y, dims.z);
	if (any(tid >= dims))
		return;
	const VolumetricCloudData info = VolumetricCloudBuffer[0];
	const float3 direction = CloudCubeDirection(tid.xy, tid.z, dims.x);
	const float2 tracePixel = clamp((float2(tid.xy) - CloudPhaseOffset()) * 0.25, 0.0, float(dims.x / 4u - 1u));
	const float3 depthDirection = CloudCubeDirection(tracePixel, tid.z, dims.x / 4u);
	const float4 motionMetadata = TexCubeTraceAux.SampleLevel(TransmittanceSampler, depthDirection, 0);
	float uncertainty, depth;
	const float3 displacement = CloudSampleDisplacement(direction, motionMetadata, TexCubeTraceLum.SampleLevel(TransmittanceSampler, depthDirection, 0).a, TexCubeStormMotion.SampleLevel(TransmittanceSampler, depthDirection, 0), uncertainty, depth);
	const float cubeCosine = max(max(abs(direction.x), abs(direction.y)), abs(direction.z));
	const float evolutionBlend = max(info.noisePadding.y, CloudEvolutionBlend(uncertainty, depth, 0.5 * dims.x / (cubeCosine * cubeCosine)));
	const float3 cameraDelta = FrameBuffer::CameraPosAdjust.xyz - info.previousCamera - displacement;
	const float3 previousPosition = direction * DecodeCloudDepth(depth) + cameraDelta;
	const float3 previousDirection = normalize(previousPosition);
	const float3 absoluteDirection = abs(previousDirection);
	const uint face = absoluteDirection.x >= max(absoluteDirection.y, absoluteDirection.z) ? (previousDirection.x > 0 ? 0u : 1u) :
	                                                                                         (absoluteDirection.y >= absoluteDirection.z ? (previousDirection.y > 0 ? 2u : 3u) : (previousDirection.z > 0 ? 4u : 5u));
	const float2 historyUv = CloudCubePosition(previousDirection, face);
	CloudTemporalSample result;
	bool useHistory = info.historyValid != 0u && all(isfinite(previousDirection));
	if (useHistory) {
		result = ReconstructCloudCube(TexCubeHistoryTr, TexCubeHistoryLum, TexCubeHistoryAux, TexLightningCubeHistory,
			historyUv * dims.x - 0.5, face, dims.x, false);
		RebaseCloudHistoryDepth(result, direction, previousPosition, cameraDelta);
		const bool traced = all((tid.xy & 3u) == CloudPhaseOffset());
		if (traced) {
			const float3 traceDirection = CloudCubeDirection(tid.xy / 4u, tid.z, dims.x / 4u);
			const float4 color = TexCubeTraceLum.SampleLevel(TransmittanceSampler, traceDirection, 0);
			const float2 motion = CloudCubePosition(previousDirection, tid.z) - (float2(tid.xy) + 0.5) / dims.x;
			const float weight = max(CloudHistoryBlend(motion), evolutionBlend * 2.0);
			result.transmittance = BlendCloudTransmittance(result.transmittance, TexCubeTraceTr.SampleLevel(TransmittanceSampler, traceDirection, 0), weight);
			result.color = lerp(result.color, color, weight);
			result.metadata = lerp(result.metadata, TexCubeTraceAux.SampleLevel(TransmittanceSampler, traceDirection, 0), weight);
			result.lightning = lerp(result.lightning, TexLightningCubeTrace.SampleLevel(TransmittanceSampler, traceDirection, 0), weight);
		}
		if (!traced && evolutionBlend > 0.0) {
			const CloudTemporalSample current = ReconstructCloudCube(TexCubeTraceTr, TexCubeTraceLum, TexCubeTraceAux, TexLightningCubeTrace,
				(float2(tid.xy) - CloudPhaseOffset()) * 0.25, tid.z, dims.x / 4u, true);
			result.transmittance = BlendCloudTransmittance(result.transmittance, current.transmittance, evolutionBlend);
			result.color = lerp(result.color, current.color, evolutionBlend);
			result.metadata = lerp(result.metadata, current.metadata, evolutionBlend);
			result.lightning = lerp(result.lightning, current.lightning, evolutionBlend);
		}
		if (result.color.a > 0.0)
			useHistory = CloudFootprintHasCloud(TexCubeTraceLum,
				(float2(tid.xy) - CloudPhaseOffset()) * 0.25, tid.z, dims.x / 4u);
	}
	if (!useHistory) {
		result = ReconstructCloudCube(TexCubeTraceTr, TexCubeTraceLum, TexCubeTraceAux, TexLightningCubeTrace,
			(float2(tid.xy) - CloudPhaseOffset()) * 0.25, tid.z, dims.x / 4u, true);
	}
	RWTexCubeTr[tid] = saturate(result.transmittance);
	RWTexCubeLum[tid] = float4(clamp(result.color.rgb, 0.0, 65504.0), saturate(result.color.a));
	RWTexCubeAux[tid] = result.metadata;
	RWLightningCubeMask[tid] = Lightning::ResolveMasks(result.lightning, TexLightningCubeTrace.SampleLevel(TransmittanceSampler, depthDirection, 0));
}

#endif
