#ifndef WETNESS_EFFECTS_HLSLI
#define WETNESS_EFFECTS_HLSLI

#include "Common/BRDF.hlsli"
#include "Common/Game.hlsli"
#include "Common/LightDisk.hlsli"
#include "Common/OrgResources.hlsli"
#include "Common/Random.hlsli"
#include "Common/Shading.hlsli"
#include "Common/SharedData.hlsli"
#include "WetnessEffects/optimized-ggx.hlsli"

namespace WetnessEffects
{
	ORG_HEADER_SRV(Texture2D<float4>, TexPrecipOcclusion, 70)

	// https://github.com/BelmuTM/Noble/blob/master/LICENSE.txt

	float SmoothstepDeriv(float x)
	{
		return 6.0 * x * (1. - x);
	}

	float RainFade(float normalised_t)
	{
		const float rain_stay = .5;

		if (normalised_t < rain_stay)
			return 1.0;

		float val = lerp(1.0, 0.0, (normalised_t - rain_stay) / (1.0 - rain_stay));
		return val * val;
	}

	// xyz - ripple normal, w - splotches
	float4 GetRainDrops(float3 worldPos, float t, float3 normal, float rippleStrengthModifier = 1.0, float2 flowOffset = float2(0.0, 0.0), bool enableRipples = true, bool enableSplashes = true)
	{
		// Apply flow offset to world position for flow-aware ripple positioning
		worldPos.xy += flowOffset;

		// Precompute constants
		float uintToFloat = rcp(4294967295.0);
		float rippleBreadthRcp = rcp(SharedData::wetnessEffectsSettings.RippleBreadth);
		float intervalRcp = SharedData::wetnessEffectsSettings.RaindropIntervalRcp;
		float lifetimeRcp = SharedData::wetnessEffectsSettings.RippleLifetimeRcp;

		// Calculate grid coordinates
		float2 gridUV = worldPos.xy * SharedData::wetnessEffectsSettings.RaindropGridSizeRcp + normal.xy;
		int2 grid = floor(gridUV);
		gridUV -= grid;

		// Initialize output values
		float3 rippleNormal = float3(0, 0, 1);
		float wetness = 0.0;

		// Early exit if no effects enabled
		enableRipples = enableRipples && SharedData::wetnessEffectsSettings.EnableRipples;
		enableSplashes = enableSplashes && SharedData::wetnessEffectsSettings.EnableSplashes;
		bool hasEffects = enableSplashes || enableRipples;
		if (!hasEffects) {
			return float4(rippleNormal, wetness * SharedData::wetnessEffectsSettings.SplashesStrength);
		}

		// Process surrounding grid cells
		for (int i = -1; i <= 1; i++) {
			for (int j = -1; j <= 1; j++) {
				int2 gridCurr = grid + int2(i, j);
				float tOffset = float(Random::iqint3(gridCurr)) * uintToFloat;

				// Calculate splashes
				[branch] if (enableSplashes)
				{
					float residual = t * intervalRcp / SharedData::wetnessEffectsSettings.SplashesLifetime + tOffset + worldPos.z * 0.001;
					uint timestep = uint(residual);
					residual -= timestep;

					uint3 hash = Random::pcg3d(uint3(asuint(gridCurr), timestep));
					float3 floatHash = float3(hash) * uintToFloat;

					if (floatHash.z < SharedData::wetnessEffectsSettings.RaindropChance) {
						float2 vec2Centre = int2(i, j) + floatHash.xy - gridUV;
						float distSqr = dot(vec2Centre, vec2Centre);
						float dropRadius = lerp(SharedData::wetnessEffectsSettings.SplashesMinRadius,
							SharedData::wetnessEffectsSettings.SplashesMaxRadius,
							float(Random::iqint3(hash.yz)) * uintToFloat);
						if (distSqr < dropRadius * dropRadius) {
							wetness = max(wetness, RainFade(residual));
						}
					}
				}

				// Calculate ripples
				[branch] if (enableRipples)
				{
					float residual = t * intervalRcp + tOffset + worldPos.z * 0.001;
					uint timestep = uint(residual);
					residual -= timestep;

					uint3 hash = Random::pcg3d(uint3(asuint(gridCurr), timestep));
					float3 floatHash = float3(hash) * uintToFloat;

					if (floatHash.z < SharedData::wetnessEffectsSettings.RaindropChance) {
						float2 vec2Centre = int2(i, j) + floatHash.xy - gridUV;
						float distSqr = dot(vec2Centre, vec2Centre);
						float rippleT = residual * lifetimeRcp;

						if (rippleT < 1.0) {
							// Vary ripple size using high-quality random hash
							uint sizeHash = Random::iqint3(hash.xy);
							float sizeVariation = lerp(0.7, 1.3, float(sizeHash) * uintToFloat);

							float rippleRadius = SharedData::wetnessEffectsSettings.RippleRadius * sizeVariation;
							float rippleR = lerp(0.0, rippleRadius, rippleT);
							float rippleInnerRadius = rippleR - SharedData::wetnessEffectsSettings.RippleBreadth;

							float bandLerp = (sqrt(distSqr) - rippleInnerRadius) * rippleBreadthRcp;
							if (bandLerp > 0.0 && bandLerp < 1.0) {
								float rippleStrength = SharedData::wetnessEffectsSettings.RippleStrength * rippleStrengthModifier;
								float deriv = (bandLerp < 0.5 ? SmoothstepDeriv(bandLerp * 2.0) : -SmoothstepDeriv(2.0 - bandLerp * 2.0)) *
								              lerp(rippleStrength, 0.0, rippleT * rippleT);

								float3 grad = float3(normalize(vec2Centre), -deriv);
								float3 bitangent = float3(-grad.y, grad.x, 0.0);
								float3 normal = normalize(cross(grad, bitangent));

								rippleNormal = ReorientNormal(normal, rippleNormal);
							}
						}
					}
				}
			}
		}

		return float4(rippleNormal, wetness * SharedData::wetnessEffectsSettings.SplashesStrength);
	}

	float3 GetWetnessSpecular(float3 N, float3 L, float3 V, float3 lightColor, float roughness)
	{
		return LightingFuncGGX_OPT3(N, V, L, roughness, 0.02) * lightColor;
	}

	uint HashWallRainBits(uint value)
	{
		value ^= value >> 16u;
		value *= 0x7FEB352Du;
		value ^= value >> 15u;
		value *= 0x846CA68Bu;
		return value ^ (value >> 16u);
	}

	float4 UnpackWallRainRandom(uint value)
	{
		return (float4(value & 255u, (value >> 8u) & 255u, (value >> 16u) & 255u, value >> 24u) + 0.5) * (1.0 / 256.0);
	}

	float4 GetWallRainNoise(float position, uint seed)
	{
		int node = int(floor(position));
		float t = frac(position);
		float2 a = UnpackWallRainRandom(HashWallRainBits(asuint(node) * 747796405u ^ seed)).xy * 2.0 - 1.0;
		float2 b = UnpackWallRainRandom(HashWallRainBits(asuint(node + 1) * 747796405u ^ seed)).xy * 2.0 - 1.0;
		return float4(lerp(a, b, t * t * (3.0 - 2.0 * t)), (b - a) * (6.0 * t * (1.0 - t)));
	}

	float2 WallRainProfile(float distance, float radius, float footprint)
	{
		float filteredRadius = radius + footprint * 0.5;
		float x = distance / filteredRadius;
		float profile = saturate(1.0 - x * x);
		float coverage = radius / filteredRadius;
		return float2(profile * profile, -4.0 * x * profile / filteredRadius) * coverage;
	}

	float2 WallRainRamp(float position, float start, float end)
	{
		float t = saturate((position - start) / (end - start));
		return float2(t * t * (3.0 - 2.0 * t), 6.0 * t * (1.0 - t) / (end - start));
	}

	float2 GetWallRainBeadUV(float2 position, float2 asymmetry, float taper, float neck)
	{
		float2 square = position * position;
		float2 bend = square / (1.0 + square);
		float vertical = position.y * rsqrt(1.0 + square.y);
		return float2(position.x * (1.0 - taper * vertical + neck * (rcp(1.0 + 4.0 * square.y) - 0.2)) + asymmetry.x * bend.y,
			position.y + asymmetry.y * bend.x);
	}

	float3 GetWallRainBead(float2 position, float2 footprint, float width, float headLength, float heightRatio, float angle, float2 asymmetry, float taper, float neck)
	{
		float sinAngle, cosAngle;
		sincos(angle, sinAngle, cosAngle);
		float2 axisX = float2(cosAngle, sinAngle);
		float2 axisY = float2(-sinAngle, cosAngle);
		float2 local = float2(dot(position, axisX) / width, dot(position, axisY) / headLength);
		float2 uv = GetWallRainBeadUV(local, asymmetry, taper, neck);
		float radiusSquared = dot(uv, uv);
		float radius = sqrt(radiusSquared);
		float2 surfacePosition = local / max(radius, 1.0);
		float2 surfaceUV = GetWallRainBeadUV(surfacePosition, asymmetry, taper, neck);
		surfaceUV /= max(length(surfaceUV), 1.0);
		float2 invSquare = rcp(1.0 + surfacePosition * surfacePosition);
		float2 bendDerivative = 2.0 * surfacePosition * invSquare * invSquare;
		float vertical = surfacePosition.y * sqrt(invSquare.y);
		float verticalDerivative = invSquare.y * sqrt(invSquare.y);
		float neckProfile = rcp(1.0 + 4.0 * surfacePosition.y * surfacePosition.y);
		float2 localGradient = float2(
			(1.0 - taper * vertical + neck * (neckProfile - 0.2)) * surfaceUV.x + asymmetry.y * bendDerivative.x * surfaceUV.y,
			(asymmetry.x * bendDerivative.y - surfacePosition.x * (taper * verticalDerivative + 8.0 * neck * surfacePosition.y * neckProfile * neckProfile)) * surfaceUV.x + surfaceUV.y);
		float2 radialGradient = axisX * (localGradient.x / width) + axisY * (localGradient.y / headLength);
		float edgeWidth = max(dot(abs(radialGradient), footprint) / max(min(radius, 1.0), 1e-4), 0.002);
		float coverage = 1.0 - smoothstep(1.0 - edgeWidth * 0.5, 1.0 + edgeWidth * 0.5, radius);
		float capRadius = (1.0 + heightRatio * heightRatio) / (2.0 * heightRatio);
		float capDepth = sqrt(capRadius * capRadius - min(radiusSquared, 1.0));
		float2 slope = -width * radialGradient / capDepth;
		return float3(slope * coverage, coverage);
	}

	struct WallRainProjection
	{
		float2 position;
		float2 footprint;
		float2x2 metric;
		float2 down;
		float slope;
	};

	float GetWallRainTravelLimit(float2 margin, float2 direction)
	{
		float2 limit = max(margin, 0.0) / max(abs(direction), 1e-4);
		return min(limit.x, limit.y);
	}

	float4 GetWallRainDrop(float2 position, WallRainProjection projection, float2 cellSize, float4 random, float age, float lifetime, float layerScale)
	{
		float2 footprint = projection.footprint;
		bool stormLayer = layerScale < 1.0;
		float width = (stormLayer ? 0.0024 : 0.003) * lerp(0.55, 1.2, random.y) * SharedData::wetnessEffectsSettings.WallRainDropSize;
		position = mul(projection.metric, position - (random.xz - 0.5) * cellSize);
		float bendAmplitude = cellSize.x * 0.02;
		float bendFrequency = 5.0 / layerScale;
		if (abs(position.x) > width * 1.6 + bendAmplitude + footprint.x + bendAmplitude * bendFrequency * footprint.y)
			return 0.0;
		float phase = saturate(age / lifetime);
		float birth = saturate(age / 0.006);
		float waterLife = birth * (1.0 - smoothstep(0.45, 0.9, phase));
		float dampLife = birth * (1.0 - smoothstep(0.65, 1.0, phase));
		float4 shape = frac(random.zwxy * float4(13.17, 7.31, 19.73, 11.91));
		float bondNumber = width * width / (0.0027 * 0.0027);
		float deformation = bondNumber / (1.0 + bondNumber);
		float mobility = smoothstep(0.25 + shape.z * 0.15, 0.9 + shape.z * 0.3, bondNumber * projection.slope * (stormLayer ? 1.6 : 1.0));
		float holdTime = lerp(1.8, 0.25, mobility) * lerp(0.8, 1.2, shape.w) * (stormLayer ? 0.4 : 1.0);
		float releaseTime = stormLayer ? lerp(0.15, 0.35, shape.x) : lerp(0.35, 0.65, shape.x);
		float flowAge = max(age - holdTime, 0.0);
		float releaseAge = min(flowAge, releaseTime);
		float flowSpeed = (stormLayer ? 0.024 : 0.012) * mobility * projection.slope * SharedData::wetnessEffectsSettings.WallRainSpeed * SharedData::wetnessEffectsSettings.WallRainDropSize;
		float motion = mobility * projection.slope * saturate(flowAge / releaseTime) * saturate(SharedData::wetnessEffectsSettings.WallRainSpeed);
		float headLength = width * (lerp(0.9, 1.15, shape.y) + 0.4 * deformation * projection.slope + 0.25 * motion);
		float angle = (shape.x - 0.5) * 1.2 * (1.0 - motion * 0.7);
		float2 asymmetry = (shape.zw - 0.5) * (0.12 + 1.35 * deformation);
		float2 beadExtent = width * sqrt(6.25 + 3.99 * projection.down * projection.down) + cellSize.x * 0.02;
		float travelLimit = min(width * (stormLayer ? 7.0 : 5.0), GetWallRainTravelLimit(cellSize * 0.44 - beadExtent, projection.down));
		float travel = min(travelLimit, flowSpeed * (flowAge - releaseAge + releaseAge * releaseAge / (2.0 * releaseTime)));
		float travelTime = travelLimit / max(flowSpeed, 1e-5);
		float arrivalTime = travelTime < releaseTime * 0.5 ? sqrt(2.0 * releaseTime * travelTime) : travelTime + releaseTime * 0.5;
		float headWater = flowSpeed > 1e-5 ? 1.0 - smoothstep(arrivalTime, arrivalTime + (stormLayer ? 0.6 : 1.2), flowAge) : 1.0;
		float spawnPosition = -travelLimit * 0.4;
		float headPosition = spawnPosition + travel;
		float along = position.y - headPosition;

		float bendPhase = position.y * bendFrequency + random.z * 6.2831853;
		float bend = sin(bendPhase) * bendAmplitude;
		float bendDerivative = cos(bendPhase) * bendAmplitude * bendFrequency;
		float across = position.x - bend;
		float acrossFootprint = footprint.x + abs(bendDerivative) * footprint.y;

		float trailLength = min(width * (stormLayer ? 5.0 : 3.5) * SharedData::wetnessEffectsSettings.WallRainTrailLength, travel);
		if (abs(across) > width * 1.6 + acrossFootprint || along < -max(headLength * 1.6, trailLength) - footprint.y || along > headLength * 1.6 + footprint.y)
			return 0.0;
		float trailStrength = smoothstep(width * 0.25, width, trailLength);
		float heightRatio = lerp(0.42, 0.52, shape.x) * rsqrt(1.0 + bondNumber) * sqrt(width / headLength);
		float taper = 0.18 * deformation * projection.slope + 0.1 * motion;
		float neck = (shape.y - 0.3) * 1.4 * deformation;
		float3 bead = GetWallRainBead(float2(across, along), float2(acrossFootprint, footprint.y), width, headLength, heightRatio, angle, asymmetry, taper, neck) * headWater;
		float2 trailAcross = WallRainProfile(across, width * 0.28, acrossFootprint);
		float2 tailFade = WallRainRamp(along, -max(trailLength, width * 0.25) - footprint.y * 0.5, 0.0);
		float2 headFade = WallRainRamp(along, -headLength * 0.25 - footprint.y * 0.5, headLength * 0.5 + footprint.y * 0.5);
		float2 trailAlong = float2(tailFade.x * (1.0 - headFade.x), tailFade.y * (1.0 - headFade.x) - tailFade.x * headFade.y) * trailStrength;
		float2 dampAcross = WallRainProfile(across, width * 0.9, acrossFootprint);

		float trail = trailAcross.x * trailAlong.x;
		float water = saturate(bead.z + trail) * waterLife;
		float damp = max(bead.z * 0.2, dampAcross.x * trailAlong.x * 0.35) * dampLife;
		float2 slope = bead.xy;
		slope += float2(trailAcross.y * trailAlong.x, trailAcross.x * trailAlong.y) * width * 0.06 * (1.0 - bead.z);
		slope *= waterLife;
		slope.y -= slope.x * bendDerivative;
		float normalFade = 1.0 - smoothstep(width, width * 4.0, max(acrossFootprint, footprint.y));
		return float4(slope * normalFade, water, damp);
	}

	float4 GetWallRainStreakEvent(float2 position, WallRainProjection projection, float2 cellSize, float4 random, uint seed, float age, float lifetime, bool stormLayer)
	{
		float2 footprint = projection.footprint;
		position = mul(projection.metric, position - (random.xz - 0.5) * cellSize * float2(0.5, 1.0));
		float width = 0.0014 * lerp(0.8, 1.2, random.y) * SharedData::wetnessEffectsSettings.WallRainDropSize;
		float headLength = width * 3.6;
		float2 downSquared = projection.down * projection.down;
		float2 extent = width * (2.2 * sqrt(saturate(1.0 - downSquared)) + sqrt(6.25 + 6.71 * downSquared));
		float halfLength = max(1e-4, min(0.11 * lerp(0.7, 1.3, random.x) * SharedData::wetnessEffectsSettings.WallRainTrailLength,
										 GetWallRainTravelLimit(cellSize * 0.4 - extent, projection.down)));
		if (abs(position.x) > width * 4.7 + footprint.x || abs(position.y) > halfLength + headLength + footprint.y)
			return 0.0;

		static const float waterKinematicViscosity = 1e-6;
		float filmThickness = lerp(0.00008, 0.000125, random.y) * (stormLayer ? 1.4 : 0.8);
		float flowSpeed = (9.81 / (3.0 * waterKinematicViscosity)) * filmThickness * filmThickness * projection.slope;
		flowSpeed *= SharedData::wetnessEffectsSettings.WallRainSpeed * SharedData::wetnessEffectsSettings.WallRainDropSize;
		float releaseTime = stormLayer ? lerp(0.2, 0.4, random.z) : lerp(0.7, 1.2, random.z);
		float holdTime = stormLayer ? lerp(0.05, 0.18, random.x) : lerp(0.5, 1.2, random.x);
		float flowAge = max(age - holdTime, 0.0);
		float releaseAge = min(flowAge, releaseTime);
		float travel = flowSpeed * (flowAge - releaseAge + releaseAge * releaseAge / (2.0 * releaseTime));
		float headPosition = -halfLength + min(travel, 2.0 * halfLength);
		float travelTime = (2.0 * halfLength) / max(flowSpeed, 1e-5);
		float arrivalTime = travelTime < releaseTime * 0.5 ? sqrt(2.0 * releaseTime * travelTime) : travelTime + releaseTime * 0.5;
		float headDrainTime = stormLayer ? 2.5 : 3.5;
		float headWater = smoothstep(0.0, 0.15, flowAge) * (1.0 - smoothstep(arrivalTime, arrivalTime + headDrainTime, flowAge));
		float eventLife = saturate(age / 0.02) * (1.0 - smoothstep(0.65, 1.0, age / lifetime));
		float trailAge = max(flowAge - releaseTime * 0.5 - max(position.y + halfLength, 0.0) / max(flowSpeed, 1e-5), 0.0);
		float drainageTime = stormLayer ? lerp(4.0, 6.0, random.x) : lerp(7.0, 11.0, random.x);
		float filmLevel = rsqrt(1.0 + trailAge / drainageTime);
		float filmDerivative = trailAge > 0.0 && position.y > -halfLength && flowSpeed > 1e-5 ?
		                           0.5 * filmLevel * filmLevel * filmLevel / (drainageTime * flowSpeed) :
		                           0.0;
		float frequency = lerp(18.0, 35.0, random.w);
		float4 noise = GetWallRainNoise(position.y * frequency + random.z * 13.0, seed);
		float bend = width * noise.x;
		float bendDerivative = width * noise.z * frequency;
		float2 headProfile = WallRainProfile(position.y - headPosition - headLength * 0.15, headLength * 1.5, 0.0) * headWater;
		float streamWidth = width * (0.95 + 0.45 * noise.y + 1.1 * headProfile.x);
		float widthDerivative = width * (0.45 * noise.w * frequency + 1.1 * headProfile.y);
		float endDistance = position.y - clamp(position.y, -halfLength, headPosition);
		float2 uv = float2((position.x - bend) / streamWidth, endDistance / headLength);
		float radiusSquared = dot(uv, uv);
		float radius = sqrt(radiusSquared);
		float2 edgeUV = uv / max(radius, 1.0);
		float2 radialGradient = float2(edgeUV.x / streamWidth,
			edgeUV.y / headLength - edgeUV.x * (bendDerivative + edgeUV.x * widthDerivative) / streamWidth);
		float edgeWidth = clamp(dot(abs(radialGradient), footprint) / max(min(radius, 1.0), 1e-4), 0.002, 0.5);
		float coverage = 1.0 - smoothstep(1.0 - edgeWidth * 0.5, 1.0 + edgeWidth * 0.5, radius);
		static const float capRadius = (1.0 + 0.32 * 0.32) / (2.0 * 0.32);
		float capDepth = sqrt(capRadius * capRadius - min(radiusSquared, 1.0));
		float2 slope = float2(0.0, widthDerivative * (capDepth - (capRadius - 0.32))) - streamWidth * radialGradient / capDepth;
		float height = streamWidth * (capDepth - (capRadius - 0.32));
		slope = (slope * filmLevel + float2(0.0, height * filmDerivative)) * coverage;
		float normalFade = 1.0 - smoothstep(width, width * 4.0, max(footprint.x + abs(bendDerivative) * footprint.y, footprint.y));
		float detailFade = 1.0 - smoothstep(width * 4.0, width * 12.0, max(footprint.x, footprint.y));
		return float4(slope * normalFade, coverage, coverage * 0.5) * (eventLife * detailFade);
	}

	static const uint WALL_RAIN_LAYER_COUNT = 4u;

	struct WallRainLayer
	{
		bool storm;
		bool streaks;
		float2 cellSize;
		float2 positionOffset;
		float scale;
		uint seed;
		float eventDensity;
		int sampleCount;  // Two per stream: the current and the previous cycle
		float detailFade;
	};

	/** @brief Returns the settings of a rain layer: bit 0 of index selects the storm layers, bit 1 the streaks. */
	WallRainLayer GetWallRainLayer(uint index, float2 streakCellSize, float rainAmount, float footprint)
	{
		WallRainLayer layer;
		layer.storm = (index & 1u) != 0u;
		layer.streaks = (index & 2u) != 0u;
		bool stormDrops = layer.storm && !layer.streaks;
		layer.scale = stormDrops ? 0.4 : 1.0;
		layer.positionOffset = stormDrops ? float2(0.731, 1.173) : 0.0;
		layer.seed = layer.streaks ? (layer.storm ? 59u : 37u) : (layer.storm ? 19u : 0u);
		float2 dropCellSize = (layer.storm ? float2(0.024, 0.048) : float2(0.045, 0.09)) * max(SharedData::wetnessEffectsSettings.WallRainDropSize, 1.0);
		layer.cellSize = layer.streaks ? streakCellSize * float2(layer.storm ? 0.8 : 1.0, 1.0) : dropCellSize;

		float cellWidth = layer.streaks ? min(layer.cellSize.x, layer.cellSize.y) : layer.cellSize.x;
		float fadeEnd = cellWidth * (layer.streaks ? 0.16 : 0.24);
		float detailLimit = layer.streaks ? min(0.00168 * SharedData::wetnessEffectsSettings.WallRainDropSize * 12.0, fadeEnd) : fadeEnd;
		layer.detailFade = 1.0 - smoothstep(cellWidth * 0.08, fadeEnd, footprint);

		float rainCoverage = layer.storm ? smoothstep(0.15, 0.85, rainAmount) * rainAmount * rainAmount : sqrt(rainAmount);
		float eventDensity = rainCoverage * SharedData::wetnessEffectsSettings.WallRainDensity * (layer.streaks ? 0.95 : (layer.storm ? 1.5 : 0.6));
		if (layer.streaks)
			eventDensity /= 1.0 + eventDensity;
		layer.eventDensity = footprint < detailLimit ? eventDensity : 0.0;
		layer.sampleCount = 2 * int(ceil(layer.eventDensity));
		return layer;
	}

	struct WallRainSum
	{
		float4 flow;
		float normalCoverage;
	};

	void AddWallRainSample(inout WallRainSum sum, float4 waterSample)
	{
		sum.flow.xy += waterSample.xy;
		sum.flow.zw = 1.0 - (1.0 - sum.flow.zw) * (1.0 - waterSample.zw);
		sum.normalCoverage += waterSample.z;
	}

	/** @brief Returns the sum's flow with slopes averaged over its water coverage. */
	float4 ResolveWallRainSum(WallRainSum sum)
	{
		return float4(sum.flow.xy / max(sum.normalCoverage, 1.0), sum.flow.zw);
	}

	/** @brief Returns a layer's flow. streaks is layer.streaks as a literal, so that each kind's loops hold only its own values. */
	float4 GetWallRainLayerFlow(WallRainProjection projection, WallRainLayer layer, uint axisSeed, bool streaks)
	{
		float2 position = projection.position + layer.positionOffset;
		float columnPosition = position.x / layer.cellSize.x;
		int baseColumn = int(floor(columnPosition));
		int columnStep = frac(columnPosition) < 0.5 ? -1 : 1;
		float activeFade = streaks ? 0.08 : 0.04;
		WallRainSum sum = (WallRainSum)0;
		[loop] for (int neighbour = 0; neighbour < 4; neighbour++)
		{
			int column = baseColumn + (neighbour >> 1) * columnStep;
			float rowOffset = float(column & 1) * 0.5;
			float rowPosition = position.y / layer.cellSize.y + rowOffset;
			int rowStep = frac(rowPosition) < 0.5 ? -1 : 1;
			int2 cell = int2(column, int(floor(rowPosition)) + (neighbour & 1) * rowStep);
			float2 localPosition = position - (float2(cell) + float2(0.5, 0.5 - rowOffset)) * layer.cellSize;
			uint cellSeed = HashWallRainBits(asuint(cell.x) * 1597334677u ^ asuint(cell.y) * 3812015801u ^ (axisSeed + layer.seed));
			[loop] for (int sampleIndex = 0; sampleIndex < layer.sampleCount; sampleIndex++)
			{
				uint stream = uint(sampleIndex >> 1);
				uint streamSeed = stream == 0u ? cellSeed : HashWallRainBits(cellSeed ^ (stream * 277803737u));
				float4 timing = UnpackWallRainRandom(streamSeed);
				float dropInterval = layer.storm ? lerp(0.8, 1.3, timing.z) : lerp(4.0, 6.0, timing.z);
				float streamInterval = layer.storm ? lerp(4.0, 6.0, timing.z) : lerp(8.0, 12.0, timing.z);
				float interval = streaks ? streamInterval : dropInterval;
				float clock = SharedData::wetnessEffectsSettings.Time / interval + timing.x;
				int cycle = int(floor(clock));
				float lifetime = interval * 1.85;
				int previous = sampleIndex & 1;
				float age = (frac(clock) + previous) * interval;
				if (age < lifetime) {
					uint eventSeed = HashWallRainBits(streamSeed ^ (asuint(cycle - previous) * 747796405u + 0xA511E9B3u));
					float4 random = UnpackWallRainRandom(eventSeed);
					float activity = saturate(layer.eventDensity - float(stream));
					float active = smoothstep(random.w * (1.0 - activeFade), random.w * (1.0 - activeFade) + activeFade, activity);
					if (active > 0.0) {
						float4 waterSample;
						if (streaks) {
							waterSample = GetWallRainStreakEvent(localPosition, projection, layer.cellSize, random, eventSeed, age, lifetime, layer.storm);
						} else {
							waterSample = GetWallRainDrop(localPosition, projection, layer.cellSize, random, age, lifetime, layer.scale);
						}
						AddWallRainSample(sum, waterSample * (layer.detailFade * active));
					}
				}
			}
		}
		return ResolveWallRainSum(sum);
	}

	struct WallRainState
	{
		float3 gradient;
		float water;
		float damp;
	};

	WallRainProjection GetWallRainCoordinates(float3 position, float3 normal, float3 across, float3 down, float2 footprint, float slope, float3 axisU, float3 axisV, float3 axisN)
	{
		float normalComponent = dot(normal, axisN);
		float3 tangentU = axisU - axisN * (dot(normal, axisU) / normalComponent);
		float3 tangentV = axisV - axisN * (dot(normal, axisV) / normalComponent);
		WallRainProjection projection;
		projection.position = float2(dot(position, axisU), dot(position, axisV));
		projection.footprint = footprint;
		projection.metric = float2x2(dot(tangentU, across), dot(tangentV, across), dot(tangentU, down), dot(tangentV, down));
		projection.down = float2(dot(down, axisU), dot(down, axisV));
		projection.slope = slope;
		return projection;
	}

	/**
	 * @brief Sums the rain flow over the projection axes and layers.
	 *
	 * The loop follows a bitmask of the pairs the settings allow, and a pixel skips those it does not need. The mask comes from
	 * constants, so a pair's values are the same for the whole wave and take no register per pixel. With constant loop counts AMD
	 * drivers unroll the drop and streak code into six copies.
	 */
	float4 GetWallRainFlow(float3 position, float3 across, float3 down, float2 footprint, float slope, float3 weights)
	{
		float rainAmount = max(SharedData::wetnessEffectsSettings.Raining, 0.0) * 1.5;
		float stormWeight = smoothstep(0.15, 0.85, rainAmount);
		float streakWeight = SharedData::wetnessEffectsSettings.WallRainLayering * 0.5 * slope;
		uint layerMask = (stormWeight > 0.0 ? 3u : 1u) * (streakWeight > 0.0 ? 5u : 1u);
		uint3 axisMasks = uint3(weights > 0.0) * (layerMask << (uint3(0, 1, 2) * WALL_RAIN_LAYER_COUNT));
		uint activeMask = axisMasks.x | axisMasks.y | axisMasks.z;
		uint pending = (stormWeight > 0.0 ? 0x333u : 0x111u) * (SharedData::wetnessEffectsSettings.WallRainLayering > 0.0 ? 5u : 1u);

		float4 flow = 0.0;
		WallRainSum axisSum = (WallRainSum)0;
		[loop] while (pending != 0u)
		{
			uint current = firstbitlow(pending);
			uint axis = current / WALL_RAIN_LAYER_COUNT;
			float3 axisU = axis == 0 ? float3(0, 1, 0) : float3(1, 0, 0);
			float3 axisV = axis == 2 ? float3(0, 1, 0) : float3(0, 0, -1);
			float3 axisN = axis == 0 ? float3(1, 0, 0) : (axis == 1 ? float3(0, 1, 0) : float3(0, 0, 1));
			uint axisSeed = axis == 0 ? 3u : (axis == 1 ? 11u : 23u);
			float2 streakCellSize = axis == 2 ? float2(0.16, 0.16) : float2(0.045, 0.42);
			WallRainProjection projection = GetWallRainCoordinates(position, cross(across, down), across, down, footprint, slope, axisU, axisV, axisN);
			WallRainLayer layer = GetWallRainLayer(current % WALL_RAIN_LAYER_COUNT, streakCellSize, rainAmount, max(footprint.x, footprint.y));

			[branch] if ((activeMask & (1u << current)) != 0u && layer.sampleCount > 0)
			{
				[branch] if (layer.streaks)
				{
					AddWallRainSample(axisSum, GetWallRainLayerFlow(projection, layer, axisSeed, true) * streakWeight * (layer.storm ? stormWeight : 1.0));
				}
				else
				{
					AddWallRainSample(axisSum, GetWallRainLayerFlow(projection, layer, axisSeed, false) * (layer.storm ? stormWeight : 1.0));
				}
			}
			pending &= pending - 1u;
			if (pending == 0u || firstbitlow(pending) / WALL_RAIN_LAYER_COUNT != axis) {
				flow += ResolveWallRainSum(axisSum) * (axis == 0 ? weights.x : (axis == 1 ? weights.y : weights.z));
				axisSum = (WallRainSum)0;
			}
		}
		return flow;
	}

	WallRainState GetWallRainState(float3 rainPosition, float3 vertexNormal, float3 positionDx, float3 positionDy, float3 rainPositionDx, float3 rainPositionDy, bool attachToModel)
	{
		WallRainState state = (WallRainState)0;
		bool validProjection = true;
		float3 position = rainPosition * GAME_UNIT_TO_M;
		float slope = length(vertexNormal.xy);
		float3 down = slope > 1e-4 ? (vertexNormal * vertexNormal.z - float3(0, 0, 1)) / slope : float3(0, -1, 0);
		float3 rainNormal = vertexNormal;
		float3 reciprocalX = 0.0;
		float3 reciprocalY = 0.0;
		[branch] if (attachToModel)
		{
			float3 worldArea = cross(positionDx, positionDy);
			float3 modelArea = cross(rainPositionDx, rainPositionDy);
			float worldAreaSquared = dot(worldArea, worldArea);
			float modelAreaSquared = dot(modelArea, modelArea);
			validProjection = !(worldAreaSquared <= max(1e-20, dot(positionDx, positionDx) * dot(positionDy, positionDy) * 1e-8) ||
								modelAreaSquared <= max(1e-20, dot(rainPositionDx, rainPositionDx) * dot(rainPositionDy, rainPositionDy) * 1e-8));
			if (validProjection) {
				reciprocalX = cross(positionDy, worldArea) / worldAreaSquared;
				reciprocalY = cross(worldArea, positionDx) / worldAreaSquared;
				rainNormal = modelArea * rsqrt(modelAreaSquared) * (dot(worldArea, vertexNormal) < 0.0 ? -1.0 : 1.0);
				if (slope > 1e-4) {
					down = rainPositionDx * dot(reciprocalX, down) + rainPositionDy * dot(reciprocalY, down);
				}
				if (slope <= 1e-4 || dot(down, down) <= 1e-12) {
					float3 axis = abs(rainNormal.z) < 0.999 ? float3(0, 0, 1) : float3(0, 1, 0);
					down = rainNormal * dot(rainNormal, axis) - axis;
				}
				down *= rsqrt(max(dot(down, down), 1e-20));
			}
		}
		if (validProjection) {
			float3 across = normalize(cross(down, rainNormal));
			float2 footprint = (abs(float2(dot(rainPositionDx, across), dot(rainPositionDx, down))) + abs(float2(dot(rainPositionDy, across), dot(rainPositionDy, down)))) * GAME_UNIT_TO_M;
			float3 worldAcross = across;
			float3 worldDown = down;
			[branch] if (attachToModel)
			{
				worldAcross = reciprocalX * dot(rainPositionDx, across) + reciprocalY * dot(rainPositionDy, across);
				worldDown = reciprocalX * dot(rainPositionDx, down) + reciprocalY * dot(rainPositionDy, down);
			}
			float3 weights = smoothstep(0.35, 0.75, abs(rainNormal));
			weights *= weights;
			weights /= weights.x + weights.y + weights.z;
			float4 flow = GetWallRainFlow(position, across, down, footprint, slope, weights);

			state.gradient = (worldAcross * flow.x + worldDown * flow.y) / length(weights);
			state.gradient -= vertexNormal * dot(state.gradient, vertexNormal);
			state.gradient *= SharedData::wetnessEffectsSettings.WallRainNormalStrength;
			state.water = flow.z;
			state.damp = flow.w;
		}
		return state;
	}

	/** @brief Returns the rain flow strength before puddles and splashes cover it, 0 when the effect is off. */
	float GetWallRainFlowBlend(float3 worldPosition, float3 vertexNormal, float wetnessOcclusion, float nearFactor)
	{
		if (!SharedData::wetnessEffectsSettings.EnableWetnessEffects ||
			!SharedData::wetnessEffectsSettings.EnableRaindropFx ||
			!SharedData::wetnessEffectsSettings.EnableWallRain ||
			SharedData::wetnessEffectsSettings.WallRainDensity <= 0.0)
			return 0.0;

		float rainAmount = smoothstep(0.0, 0.15, SharedData::wetnessEffectsSettings.Raining);
		float flowRange = max(SharedData::wetnessEffectsSettings.RaindropFxRange, 1.0);
		float distanceFade = 1.0 - smoothstep(flowRange * 0.7, flowRange, length(worldPosition));
		float rainExposure = smoothstep(-0.35, 0.0, vertexNormal.z);
		return rainAmount * saturate(wetnessOcclusion * 2.0) * nearFactor * distanceFade * rainExposure;
	}

	static const float SPLASH_OCCLUSION_CUTOFF = 0.5;
	static const float SHORE_EDGE_FADE = 2048.0;

	/** @brief Returns how much of an upward surface splashes cover. They hide the rain flow. */
	float GetSplashCoverage(float3 vertexNormal, float wetnessOcclusion)
	{
		bool splashesVisible = SharedData::wetnessEffectsSettings.EnableSplashes && SharedData::wetnessEffectsSettings.SplashesStrength > 0.0 &&
		                       SharedData::wetnessEffectsSettings.RaindropChance > 0.0;
		return splashesVisible ? smoothstep(0.5, 0.9, vertexNormal.z) * smoothstep(SPLASH_OCCLUSION_CUTOFF * 0.5, SPLASH_OCCLUSION_CUTOFF, wetnessOcclusion) : 0.0;
	}

	struct SurfaceWetnessState
	{
		float3 normal;
		float roughness;
		float glossinessAlbedo;
		float glossinessSpecular;
	};

	SurfaceWetnessState InitSurfaceWetnessState(float3 normal, float roughness)
	{
		SurfaceWetnessState state;
		state.normal = normal;
		state.roughness = roughness;
		state.glossinessAlbedo = 0.0;
		state.glossinessSpecular = 0.0;
		return state;
	}

	float GetSurfaceWetnessRoughness(float glossinessSpecular)
	{
		static const float wetnessMinPuddleRoughness = 0.05;
		return max(saturate(1.0 - glossinessSpecular), wetnessMinPuddleRoughness);
	}

	float2 GetParallaxSampleOffset(float2 offset, float2 uvDx, float2 uvDy, float heightWeight)
	{
		float determinant = uvDx.x * uvDy.y - uvDx.y * uvDy.x;
		float squaredArea = dot(uvDx, uvDx) * dot(uvDy, uvDy);
		float2 sampleOffset = 0.0;
		if (heightWeight > 0.0 && determinant * determinant > max(1e-20, squaredArea * 1e-8))
			sampleOffset = float2(offset.x * uvDy.y - offset.y * uvDy.x, offset.y * uvDx.x - offset.x * uvDx.y) / determinant;
		return sampleOffset;
	}

	SurfaceWetnessState GetSurfaceWetnessState(
		float3 worldPosition,
		float3 ripplePosition,
		float3 puddlePosition,
		float3 shadingNormal,
		float3 vertexNormal,
		float waterHeight,
		float wetnessOcclusion,
		float nearFactor,
		float rainWetnessOverride,
		float rainWetnessAdd,
		bool enablePuddleEffects,
		bool enableRainFlowEffects,
		WallRainState rainFlow,
		float2 surfaceHeight = float2(0.5, 0.0))
	{
		SurfaceWetnessState state = InitSurfaceWetnessState(shadingNormal, 1.0);
		float heightEdge = max(fwidth(surfaceHeight.x), 0.01);

		float wetnessDistToWater = abs(worldPosition.z - waterHeight);
		float shoreFactor = saturate(1.0 - (wetnessDistToWater / SharedData::wetnessEffectsSettings.ShoreRange));
		float shoreFactorAlbedo = (worldPosition.z < waterHeight) ? 1.0 : shoreFactor;
		// LOD land is never wet, so shores dry out over the last SHORE_EDGE_FADE units of the loaded cells.
		float2 loadedOffset = abs(worldPosition.xy + SharedData::GetWorldEyePosition().xy - SharedData::wetnessEffectsSettings.LoadedArea.xy);
		float loadedEdge = SharedData::wetnessEffectsSettings.LoadedArea.z - max(loadedOffset.x, loadedOffset.y);
		float maxShoreWetness = SharedData::wetnessEffectsSettings.MaxShoreWetness * smoothstep(0.0, SHORE_EDGE_FADE, loadedEdge);

		float minWetnessValue = SharedData::wetnessEffectsSettings.MinRainWetness;
		float minWetnessAngle = saturate(max(minWetnessValue, vertexNormal.z));
		float flatnessAmount = smoothstep(SharedData::wetnessEffectsSettings.PuddleMaxAngle, 1.0, minWetnessAngle);

		float dryRainWetness = max(SharedData::wetnessEffectsSettings.Wetness * minWetnessAngle * SharedData::wetnessEffectsSettings.MaxRainWetness, 0.0);
		if (rainWetnessOverride >= 0.0) {
			dryRainWetness = rainWetnessOverride;
		}
		dryRainWetness += rainWetnessAdd;
		float dryPuddleWetness = enablePuddleEffects ? SharedData::wetnessEffectsSettings.PuddleWetness * minWetnessAngle : 0.0;
		[branch] if (SharedData::wetnessEffectsSettings.Raining <= 0.0 && SharedData::wetnessEffectsSettings.PuddleMinWetness >= 0.0 && max(shoreFactor * maxShoreWetness, dryRainWetness) == 0.0 && dryPuddleWetness == 0.0)
		{
			state.normal = normalize(shadingNormal);
			state.glossinessAlbedo = max(0.0, shoreFactorAlbedo * maxShoreWetness);
			state.glossinessAlbedo *= state.glossinessAlbedo;
		}
		else
		{
			float4 raindropInfo = float4(0, 0, 1, 0);
			bool calculateRipples = enablePuddleEffects && SharedData::wetnessEffectsSettings.EnableRipples;
			bool calculateSplashes = rainWetnessOverride < 0.0 && SharedData::wetnessEffectsSettings.EnableSplashes;
			bool wallRainActive = enableRainFlowEffects &&
			                      SharedData::wetnessEffectsSettings.EnableWetnessEffects &&
			                      SharedData::wetnessEffectsSettings.EnableRaindropFx &&
			                      SharedData::wetnessEffectsSettings.EnableWallRain &&
			                      SharedData::wetnessEffectsSettings.WallRainDensity > 0.0;
			float impactCoverage = wallRainActive ? smoothstep(0.5, 0.9, vertexNormal.z) : 1.0;
			bool shouldCalculateRaindrops = (vertexNormal.z > 0.0) &&
			                                (impactCoverage > 0.0) &&
			                                (SharedData::wetnessEffectsSettings.Raining > 0.0) &&
			                                (SharedData::wetnessEffectsSettings.EnableRaindropFx) &&
			                                (wetnessOcclusion > SPLASH_OCCLUSION_CUTOFF) && (calculateRipples || calculateSplashes);

			[branch] if (shouldCalculateRaindrops)
			{
				float3 impactPosition = enablePuddleEffects ? puddlePosition : ripplePosition;
				raindropInfo = GetRainDrops(impactPosition, SharedData::wetnessEffectsSettings.Time, float3(0, 0, 1), flatnessAmount, float2(0, 0), calculateRipples, calculateSplashes);
				raindropInfo.w *= impactCoverage;
			}

			float rainWetness = SharedData::wetnessEffectsSettings.Wetness * minWetnessAngle * SharedData::wetnessEffectsSettings.MaxRainWetness;
			rainWetness = max(rainWetness, raindropInfo.w);
			if (rainWetnessOverride >= 0.0) {
				rainWetness = rainWetnessOverride;
			}
			rainWetness += rainWetnessAdd;

			float shoreWetness = shoreFactor * maxShoreWetness;
			float wetness = max(shoreWetness, rainWetness);

			float puddleWetness = enablePuddleEffects ? SharedData::wetnessEffectsSettings.PuddleWetness * minWetnessAngle : 0.0;
			float puddle = wetness;

			if (enablePuddleEffects && (wetness > 0.0 || puddleWetness > 0.0)) {
				float3 puddleCoords = (puddlePosition * 0.5 + 0.5) * 0.01 / SharedData::wetnessEffectsSettings.PuddleRadius;
				puddle = Random::perlinNoise(puddleCoords) * 0.5 + 0.5;
				puddle = puddle * ((minWetnessAngle / SharedData::wetnessEffectsSettings.PuddleMaxAngle) * SharedData::wetnessEffectsSettings.MaxPuddleWetness * 0.25) + 0.5;
				puddle *= lerp(wetness, puddleWetness, saturate(puddle - 0.25));
			}

			puddle *= saturate(wetnessOcclusion * 2.0) * nearFactor;

			state.glossinessAlbedo = max(puddle, shoreFactorAlbedo * maxShoreWetness);
			state.glossinessAlbedo *= state.glossinessAlbedo;

			state.glossinessSpecular = puddle;
			if (worldPosition.z < waterHeight) {
				state.glossinessSpecular *= shoreFactor;
			}

			// Rain-flow beads stay off the surface splashes cover, fading back in below the splash occlusion cutoff so
			// they do not snap there. Ripples need no term: standing water in beadCoverage already removes the beads.
			float impactSurfaceCoverage = calculateSplashes ? GetSplashCoverage(vertexNormal, wetnessOcclusion) : 0.0;

			flatnessAmount *= smoothstep(SharedData::wetnessEffectsSettings.PuddleMinWetness, 1.0, state.glossinessSpecular);

			float standingWater = enablePuddleEffects ? flatnessAmount : 0.0;
			float waterLevel = saturate((state.glossinessSpecular - SharedData::wetnessEffectsSettings.PuddleMinWetness) / max(1.0 - SharedData::wetnessEffectsSettings.PuddleMinWetness, 1e-4));
			float heightCoverage = smoothstep(0.0, heightEdge, waterLevel - surfaceHeight.x);
			standingWater *= lerp(1.0, heightCoverage, surfaceHeight.y);
			float puddleCoverage = smoothstep(0.02, 0.1, standingWater);
			float beadCoverage = (1.0 - impactSurfaceCoverage) * (1.0 - smoothstep(0.0, 0.02, standingWater));
			float3 rippleNormal = normalize(lerp(float3(0, 0, 1), raindropInfo.xyz, lerp(flatnessAmount, 1.0, 0.5)));
			state.normal = normalize(lerp(shadingNormal, rippleNormal, puddleCoverage));

			if (enableRainFlowEffects) {
				float rainFlowBlend = GetWallRainFlowBlend(worldPosition, vertexNormal, wetnessOcclusion, nearFactor) * beadCoverage;
				[branch] if (rainFlowBlend > 0.0 && worldPosition.z > waterHeight)
				{
					state.normal = normalize(state.normal - rainFlow.gradient * rainFlowBlend);
					float waterCoverage = saturate(rainFlow.water * rainFlowBlend * SharedData::wetnessEffectsSettings.WallRainWetness);
					float dampCoverage = saturate(rainFlow.damp * rainFlowBlend * SharedData::wetnessEffectsSettings.WallRainDarkening);
					state.glossinessSpecular = lerp(state.glossinessSpecular, max(state.glossinessSpecular, 0.9), waterCoverage);
					state.glossinessAlbedo = lerp(state.glossinessAlbedo, max(state.glossinessAlbedo, 1.0), dampCoverage);
				}
			}

			state.roughness = GetSurfaceWetnessRoughness(state.glossinessSpecular);
		}

		return state;
	}

	void ApplySurfaceWetnessAlbedo(inout float3 baseColor, SurfaceWetnessState wetnessState, float porosity)
	{
		float wetnessDarkeningAmount = porosity * wetnessState.glossinessAlbedo;
		baseColor = lerp(baseColor, pow(abs(baseColor), 1.0 + wetnessDarkeningAmount), 0.5);
	}

	// Returns the throughput for transmission beneath the wet surface.
	float3 ApplySurfaceWetnessDirectLighting(
		SurfaceWetnessState wetnessState,
		float3 viewDirection,
		float3 lightDirection,
		float3 lightColor,
		float specularScale,
		inout float3 diffuse,
		inout float3 specular,
		inout float3 wetnessSpecular, float2 lightDisk = float2(0.0, 1.0))
	{
		if (wetnessState.roughness >= 1.0)
			return 1.0;

		const float wetnessStrength = saturate(1.0 - wetnessState.roughness);
		const float wetnessF0 = 0.02;

		const float3 N = wetnessState.normal;
		const float3 V = viewDirection;
		const float3 L = LightDisk::SpecularDirection(N, V, lightDirection, lightDisk);
		const float3 H = normalize(V + L);

		float NdotL = saturate(dot(N, L));
		float NdotV = saturate(abs(dot(N, V)) + EPSILON_DOT_CLAMP);
		float NdotH = saturate(dot(N, H));
		float VdotH = saturate(dot(V, H));

		float D = BRDF::D_GGX(wetnessState.roughness, NdotH) * LightDisk::GGXNormalization(wetnessState.roughness, lightDisk);
		float G = BRDF::Vis_SmithJointApprox(wetnessState.roughness, NdotV, max(NdotL, EPSILON_DOT_CLAMP));
		float3 F = BRDF::F_Schlick(wetnessF0, VdotH);
		float3 wetnessF = F * wetnessStrength;

		float3 wetnessSpecularInput = D * G * wetnessF * NdotL * lightColor * specularScale;

		diffuse *= 1.0 - wetnessF;
		specular *= 1.0 - wetnessF;
		wetnessSpecular += wetnessSpecularInput;
		return 1.0 - wetnessF;
	}

	float3 ApplySurfaceWetnessIndirectLobeWeights(inout float3 diffuseLobeWeight, inout float3 specularLobeWeight, SurfaceWetnessState wetnessState, float3 viewDirection)
	{
#if defined(DYNAMIC_CUBEMAPS)
		if (wetnessState.roughness >= 1.0)
			return 0.0;

		const float wetnessF0 = 0.02;
		const float wetnessStrength = saturate(1.0 - wetnessState.roughness);

		float NdotV = saturate(abs(dot(wetnessState.normal, viewDirection)) + EPSILON_DOT_CLAMP);
		float2 specularBRDF = BRDF::EnvBRDF(wetnessState.roughness, NdotV);
		float3 wetnessLobeWeight = wetnessF0 * specularBRDF.x + specularBRDF.y;
		wetnessLobeWeight *= wetnessStrength;

		diffuseLobeWeight *= 1.0 - wetnessLobeWeight;
		specularLobeWeight *= 1.0 - wetnessLobeWeight;

		return wetnessLobeWeight;
#else
		return 0.0;
#endif
	}

	void ApplySurfaceWetnessOutput(SurfaceWetnessState wetnessState, inout float3 normal, inout float roughness)
	{
		if (wetnessState.roughness >= 1.0)
			return;

		normal = wetnessState.normal;
		roughness = wetnessState.roughness;
	}

// Debug visualization functions for DEBUG_WETNESS_EFFECTS
#ifdef DEBUG_WETNESS_EFFECTS
	/**
	 * Calculates ripple and splash effect intensities from water ripple info
	 *
	 * @param rippleInfo float4 containing scaled ripple normal (xyz) and splash intensity (w)
	 *                   Note: xyz = normalized ripple normal * intensity multiplier
	 * @param rippleMultiplier Multiplier for ripple effect intensity
	 * @param splashMultiplier Multiplier for splash effect intensity
	 * @return float2 where x=ripple effect, y=splash effect
	 */
	float2 GetDebugEffectIntensities(float4 rippleInfo, float rippleMultiplier, float splashMultiplier)
	{
		// rippleInfo.xyz is a scaled normal vector (normalized normal * intensity)
		// length() gives us the intensity/magnitude of the ripple effect
		float rippleEffect = saturate(length(rippleInfo.xyz) * rippleMultiplier);
		float splashEffect = saturate(rippleInfo.w * splashMultiplier);
		return float2(rippleEffect, splashEffect);
	}

	/**
	 * Generates debug color visualization for wetness effects
	 *
	 * @param effectIntensities float2 from GetDebugEffectIntensities()
	 * @param rippleColor Color to use for ripple visualization
	 * @param splashColor Color to use for splash visualization
	 * @param baseColor Base color to start with (default black)
	 * @param brightnessMultiplier Multiplier for effect brightness
	 * @return float3 Debug color, or (0,0,0) if no effects are active
	 */
	float3 GetDebugWetnessColor(float2 effectIntensities, float3 rippleColor, float3 splashColor, float3 baseColor = float3(0, 0, 0), float brightnessMultiplier = 1.0)
	{
		float threshold = 0.01;
		float rippleEffect = effectIntensities.x;
		float splashEffect = effectIntensities.y;

		if (rippleEffect > threshold || splashEffect > threshold) {
			float3 debugColor = baseColor;
			if (rippleEffect > threshold) {
				debugColor += rippleColor * (rippleEffect * brightnessMultiplier);
			}
			if (splashEffect > threshold) {
				debugColor += splashColor * (splashEffect * brightnessMultiplier);
			}
			return saturate(debugColor);
		}
		return float3(0, 0, 0);  // No debug override
	}

	/**
	 * Convenience function for standard water debug colors
	 */
	float3 GetDebugWetnessColorStandard(float4 rippleInfo, float rippleMultiplier, float splashMultiplier)
	{
		float2 effects = GetDebugEffectIntensities(rippleInfo, rippleMultiplier, splashMultiplier);
		float3 rippleColor = float3(1.0, 0.0, 1.0);  // BRIGHT MAGENTA
		float3 splashColor = float3(0.0, 1.0, 0.0);  // BRIGHT GREEN
		return GetDebugWetnessColor(effects, rippleColor, splashColor);
	}

	/**
	 * Convenience function for specular debug colors (extra bright)
	 */
	float3 GetDebugWetnessColorSpecular(float4 rippleInfo, float rippleMultiplier, float splashMultiplier)
	{
		float2 effects = GetDebugEffectIntensities(rippleInfo, rippleMultiplier, splashMultiplier);
		float3 rippleColor = float3(1.0, 0.0, 1.0);                                            // BRIGHT MAGENTA
		float3 splashColor = float3(0.0, 1.0, 0.0);                                            // BRIGHT GREEN
		return GetDebugWetnessColor(effects, rippleColor, splashColor, float3(0, 0, 0), 1.5);  // Extra bright
	}

	/**
	 * Convenience function for underwater debug colors (darker)
	 */
	float3 GetDebugWetnessColorUnderwater(float4 rippleInfo, float rippleMultiplier, float splashMultiplier)
	{
		float2 effects = GetDebugEffectIntensities(rippleInfo, rippleMultiplier, splashMultiplier);
		float3 rippleColor = float3(0.7, 0.0, 0.7);                                         // DARK MAGENTA
		float3 splashColor = float3(0.0, 0.7, 0.0);                                         // DARK GREEN
		return GetDebugWetnessColor(effects, rippleColor, splashColor, float3(0, 0, 0.2));  // Dark blue base
	}
#endif

	/**
	 * Calculates flow-aware ripple positioning with proper timing synchronization
	 *
	 * @param worldFlowVector Flow vector in world coordinate space
	 * @param flowStrength Flow strength (0-1) from flowmap alpha channel
	 * @param reflectionTimingScale Timing scale factor (typically 0.001 * ReflectionColor.w)
	 * @param avgFlowmapMultiplier Average multiplier from flowmap normal calculations
	 * @param uvToWorldScale Scale factor converting UV coordinates to world positioning (typically 1/8)
	 * @return float2 Flow offset to apply to ripple positioning
	 *
	 * @details This function synchronizes ripple movement timing with flowmap normal animations
	 *          by using the same mathematical relationship and dual-phase smoothstep timing.
	 *          The timing creates natural flow-based ripple movement that matches the water surface animation.
	 */
	float2 GetFlowAwareRippleOffset(float2 worldFlowVector, float flowStrength, float reflectionTimingScale, float avgFlowmapMultiplier = 9.26, float uvToWorldScale = 0.125)
	{
		// Calculate flow timing scale matching flowmap normal timing
		// Mathematical relationship: avgMultiplier × uvToWorldScale gives base flow scaling
		// uvToWorldScale (1/8) relates to the 64× texture coordinate scaling: 64 × (1/8) = 8
		float baseFlowMultiplier = avgFlowmapMultiplier * uvToWorldScale;  // ≈ 1.16
		float flowTimeScale = baseFlowMultiplier * reflectionTimingScale;

		// Calculate base flow offset with strength modulation
		float2 flowOffset = worldFlowVector * (flowTimeScale * flowStrength);

		// Apply dual-phase smoothstep timing for natural flow animation
		// This creates the essential dual-phase animation pattern used in flowmap blending
		float smoothTime = smoothstep(0.0, 1.0, frac(flowTimeScale));
		smoothTime = lerp(0.15, 1.0, smoothTime);  // Range: 0.15→1.0→0.15 (avoids complete stops)

		return flowOffset * smoothTime;
	}

}

#endif
