#ifndef REAL_RAIN_NEAR_DROP_HLSLI
#define REAL_RAIN_NEAR_DROP_HLSLI

// Drops around the camera, drawn on the engine's rain billboards: their size and place in the vertex shader, their surface
// and light in the pixel shader. The engine's shader reads its own inputs and applies its own shadows. In a pixel shader,
// include after PhysicalSky/Common.hlsli when PHYSICAL_SKY is defined.

#include "RealRain/Raindrop.hlsli"

#if defined(VSHADER)
namespace Raindrop
{
	static const float MinimumRadiusPixels = 1.0;  // Smaller drops widen to this and fade by the area they gained
	// Share of the camera's velocity in the streaks, so running at the rain streaks it towards you. Below 1, because at
	// full share drops right in front of the camera smear into long bright streaks
	static const float CameraStreakShare = 0.33;

	/** @brief A drop's size and fall speed relative to the reference drop. */
	struct Variant
	{
		float radius;      ///< True radius in game units
		float speedScale;  ///< Fall speed relative to the reference drop, in steps of 1 / SpeedSteps
	};

	/** @brief Size and speed of the drop at seed (the position its four corners share), drawn by cross-section. */
	Variant GetVariant(float3 seed)
	{
		const float diameter = SampleVisibleDiameter(asuint(seed), MinimumDiameter, MaximumDiameter);
		Variant variant;
		variant.radius = 0.5e-3 * diameter / GAME_UNIT_TO_M;
		variant.speedScale = SpeedScale(diameter);
		return variant;
	}

	/**
	 * @brief Offset of the rain volume's contents for a drop: the engine's sideways offset with the wind drift beyond the
	 * engine's and the gust push, and the drop's fall at its own terminal velocity in place of the engine's. The volume
	 * wraps around its center, so the camera's position and the center are taken out to keep drops still in the world.
	 * @param engineOffset The engine's offset, which already has both taken out, game units.
	 * @param volumeCenter Center of the volume relative to the camera, game units.
	 * @param eyeHeight World height of the drawn camera, game units.
	 */
	float3 GetVolumeOffset(Variant variant, float3 engineOffset, float3 volumeCenter, float eyeHeight)
	{
		const float fall = variant.speedScale * REAL_RAIN_SIZE_SETTINGS.FallPhase;
		return float3(engineOffset.xy + REAL_RAIN_SIZE_SETTINGS.GustPush.xy, fall - eyeHeight - volumeCenter.z);
	}

	/**
	 * @brief Clip position of a billboard corner for a physically sized drop, stretched along its motion.
	 * @param position Drop position in the space worldViewProj takes, w = 1.
	 * @param corner Sign of the corner's offset; y = 1 is the leading end.
	 * @param engineMotion Streak used until the rain's motion has been measured.
	 * @param renderSize Size of the drawn area, pixels.
	 * @param projectionScale x and y scale of the drawn camera's projection.
	 * @param coverage Opacity after widening the drop and spreading it over its streak.
	 */
	float4 PlaceDrop(Variant variant, float4 position, float2 corner, float4x4 worldViewProj, float3 engineMotion, float2 renderSize, float2 projectionScale, out float coverage)
	{
		// Streak along the measured motion once it exists; the engine's Velocity is a fixed vector
		const float4 dropVelocity = REAL_RAIN_SIZE_SETTINGS.DropVelocity;
		const float2 relativeDrift = dropVelocity.xy + REAL_RAIN_SIZE_SETTINGS.GustPush.zw - CameraStreakShare * REAL_RAIN_SIZE_SETTINGS.CameraVelocity.xy;
		const float3 velocity = float3(relativeDrift, dropVelocity.z * variant.speedScale);
		float3 motion = dropVelocity.w > 0.0 ? velocity * ShutterTime * REAL_RAIN_SIZE_SETTINGS.MotionStretch :
		                                       engineMotion * REAL_RAIN_SIZE_SETTINGS.MotionStretch;
		// The streak trails behind the drop
		float4 center = position - float4(motion * 0.5, 0);
		float4 leading = mul(worldViewProj, center + float4(motion * 0.5, 0));
		float4 trailing = mul(worldViewProj, center - float4(motion * 0.5, 0));
		float4 dropPosition = lerp(trailing, leading, corner.y * 0.5 + 0.5);

		projectionScale = abs(projectionScale);
		const float dropRadius = variant.radius;
		float2 radiusClip = dropRadius * REAL_RAIN_SIZE_SETTINGS.TextureRadiusScale * projectionScale;
		float2 radiusPixels = radiusClip * renderSize * 0.5 / max(abs(dropPosition.w), EPSILON_DIVISION);
		float rasterScale = max(1.0, MinimumRadiusPixels / max(min(radiusPixels.x, radiusPixels.y), EPSILON_DIVISION));
		float2 motionPixels = (leading.xy / max(abs(leading.w), EPSILON_DIVISION) - trailing.xy / max(abs(trailing.w), EPSILON_DIVISION)) * renderSize * 0.5;

		// The drop covers its own area once per exposure, spread over its streak at the width the eye resolves. Drawn at
		// least a pixel wide with that coverage, times Rain Visibility (1 is physical)
		float radius = sqrt(radiusPixels.x * radiusPixels.y);
		float eyeRadius = max(radius, 0.25 * EyeAcuity * projectionScale.y * renderSize.y);
		float motionLength = length(motionPixels);
		float eyeArea = Math::PI * eyeRadius * eyeRadius + 2.0 * eyeRadius * motionLength;
		coverage = saturate(REAL_RAIN_SIZE_SETTINGS.RainVisibility * Math::PI * radius * radius / max(eyeArea, EPSILON_DIVISION));

		// The quad runs along the streak towards its leading end. Fixed screen axes would thin a sideways streak to less than a pixel and mirror
		// one that rises on the screen.
		const float4 motionClip = leading - trailing;
		const float2 projectedMotion = (motionClip.xy * dropPosition.w - dropPosition.xy * motionClip.w) * renderSize;
		const float projectedLength = length(projectedMotion);
		const float2 along = projectedLength > EPSILON_DIVISION ? projectedMotion / projectedLength : float2(0, -1);
		const float2 across = float2(-along.y, along.x);
		const float2 offsetPixels = (across * corner.x * radiusPixels.x + along * corner.y * radiusPixels.y) * rasterScale;
		dropPosition.xy += offsetPixels * 2.0 / renderSize * abs(dropPosition.w);
		return dropPosition;
	}
}
#endif

#if defined(PSHADER)
#	include "Common/BRDF.hlsli"
#	include "Common/LightDisk.hlsli"
#	include "RealRain/DropLight.hlsli"

namespace Raindrop
{
	static const float WaterF0 = 0.02;
	static const float Roughness = 0.3;              // Perceptual roughness of the drop's surface highlight
	static const float TransmissionExponent = 32.0;  // Tightness of the glow of a light seen through a drop
	static const float IOR = 1.333;

	/**
	 * @brief Direction a view ray leaves a water sphere after refracting in and out. A ray entering at impact parameter b
	 * (sine of the entry angle) turns 2 (thetaI - thetaT) towards the centre line, giving an inverted ~165 degree view:
	 * sky in the drop's lower half, ground in its upper half.
	 * @param V Direction to the camera.
	 * @param N Front surface normal.
	 * @param transmittance Share of the light the two interfaces let through.
	 */
	float3 BallLensDirection(float3 V, float3 N, out float transmittance)
	{
		const float3 lateral = N - dot(N, V) * V;  // From the centre line towards the entry point
		const float b = saturate(length(lateral));
		const float deviation = 2.0 * (asin(b) - asin(b / IOR));
		// Both interfaces have the same angles, so the Schlick loss applies twice
		const float fresnel = 0.02 + 0.98 * pow(1.0 - sqrt(1.0 - b * b), 5.0);
		transmittance = (1.0 - fresnel) * (1.0 - fresnel);
		const float3 axis = b > 1e-4 ? lateral / b : 0.0;
		return cos(deviation) * -V - sin(deviation) * axis;
	}

	/** @brief Surface of a near drop at a pixel. */
	struct NearDrop
	{
		float alpha;
		float3 normal;
		float3 view;
		float3 reflectDir;
		float3 refractDir;    ///< View ray continued through the drop
		float transmittance;  ///< Share of the light behind that the drop lets through
		float fresnel;
	};

	/**
	 * @brief Reads a drop's surface, and discards pixels it doesn't cover.
	 * @param texel Raindrop texture: normal in rgb, coverage in a.
	 * @param raindropData xy: raindrop texture UV, z: coverage from PlaceDrop.
	 * @param positionWS Camera-relative position.
	 */
	NearDrop GetNearDrop(float4 texel, float3 raindropData, float3 positionWS)
	{
		NearDrop drop;
		drop.alpha = saturate(texel.w * raindropData.z * (1.0 - SharedData::realRainSettings.MotionTransparency));
		texel.y = 1.0 - texel.y;

		// A drop is round: face the viewer, as the quad leans with its streak. The tangent follows the texture's U axis, which turns with the streak.
		float3 N = normalize(-positionWS);
		float3 acrossDrop = ddx(positionWS) * ddx(raindropData.x) + ddy(positionWS) * ddy(raindropData.x);
		float3 T = normalize(acrossDrop - dot(acrossDrop, N) * N);
		float3 B = cross(N, T);
		float3x3 TBN = float3x3(T, B, N);

		float3 normalTS = normalize(texel.xyz * 2.0 - 1.0);
		float3 normalWS = normalize(mul(normalTS, TBN));

		// Antialias the edges of the drop's covered area, which the billboard now ends at
		float2 dropUV = (raindropData.xy - SharedData::realRainSettings.TextureBounds.xy) /
		                (SharedData::realRainSettings.TextureBounds.zw - SharedData::realRainSettings.TextureBounds.xy);
		float2 edgeCoverage = saturate(min(dropUV, 1.0 - dropUV) / max(fwidth(dropUV), EPSILON_DIVISION));
		drop.alpha *= edgeCoverage.x * edgeCoverage.y;
		// Near rain thickens in a gust and thins between them
		drop.alpha = saturate(drop.alpha * clamp(Gust(positionWS), 0.0, DropBurst));
		if (drop.alpha <= 0.0)
			discard;

		drop.normal = normalWS;
		drop.view = N;
		float NdotV = saturate(dot(normalWS, drop.view));
		drop.fresnel = 0.02 + 0.98 * pow(1.0 - NdotV, 5.0);

		drop.reflectDir = reflect(-drop.view, normalWS);
		drop.refractDir = BallLensDirection(drop.view, normalWS, drop.transmittance);
		return drop;
	}

	/** @brief Linear light a drop sends toward the viewer from linear lightColor arriving along L (toward the light). */
	float3 ShadeDrop(NearDrop drop, float3 lightColor, float3 L, float2 disk = float2(0.0, 1.0), float transmissionScale = 1.0)
	{
		const float3 specularLight = LightDisk::SpecularDirection(drop.normal, drop.view, L, disk);
		float3 H = normalize(drop.view + specularLight);
		float NdotL = saturate(dot(drop.normal, specularLight));
		float NdotV = saturate(dot(drop.normal, drop.view));
		float NdotH = saturate(dot(drop.normal, H));
		float VdotH = saturate(dot(drop.view, H));
		float3 specular = BRDF::D_GGX(Roughness, NdotH) * BRDF::Vis_SmithJointApprox(Roughness, NdotV, NdotL) *
		                  BRDF::F_Schlick(WaterF0, VdotH) * NdotL * LightDisk::GGXNormalization(Roughness, disk);

		// A light behind the drop is seen through it along the refracted view ray; normalized Phong lobe
		float transmissionLobe = LightDisk::PhongCosine(drop.refractDir, L, TransmissionExponent, disk) * (TransmissionExponent + 2.0) / Math::TAU;
		float3 transmission = transmissionLobe * (1.0 - BRDF::F_Schlick(WaterF0, NdotV)) * transmissionScale;

		return lightColor * (specular + transmission);
	}

	/** @brief Lamps and fires from the rain's own light list, as the shells take them, so drops are lit without Light Limit Fix. */
	float3 ListedLighting(NearDrop drop, float3 positionWS)
	{
		float3 lighting = 0.0;
		const uint lightCount = min(SharedData::realRainSettings.LightCount, MaxLights);
		[loop] for (uint lightIndex = 0; lightIndex < lightCount; ++lightIndex)
		{
			const DropLightSource light = GetLight(lightIndex);
			const float3 toLight = light.position - positionWS;
			const float distanceSq = dot(toLight, toLight);
			lighting += ShadeDrop(drop, light.color * DropAttenuation(light, distanceSq), toLight * rsqrt(max(distanceSq, 1e-6)));
		}
		return lighting;
	}
}
#endif

#endif
