#ifndef REAL_RAIN_DROP_LIGHT_HLSLI
#define REAL_RAIN_DROP_LIGHT_HLSLI

// Light reaching the drops: the sky and ground behind them, and the scene's lights. Include after
// RealRain/Raindrop.hlsli and, when PHYSICAL_SKY is defined, after PhysicalSky/Common.hlsli.

namespace Raindrop
{
	/**
	 * @brief Physical Sky's sky and cloud radiance in a direction, lifted to at least HorizonBlend above the horizon.
	 * @return Linear radiance; zero when Physical Sky isn't rendering or its textures aren't bound.
	 */
	float3 PhysicalSkyRadiance(float3 direction, SamplerState samp)
	{
#if defined(PHYSICAL_SKY)
		if (!SharedData::physSkyData.enabled)
			return 0.0;
		const float3 up = normalize(float3(direction.xy, max(direction.z, HorizonBlend)));
		float3 radiance = ColorManagement::SceneToLinear(PhysSky::SampleSky(up, 0.0, samp));
		if (SharedData::physSkyData.enableVolumetricClouds)
			radiance = radiance * PhysSky::TexVolCubeTr.SampleLevel(samp, up, 0) + PhysSky::TexVolCubeLum.SampleLevel(samp, up, 0).rgb;
		return max(radiance, 0.0);
#else
		return 0.0;
#endif
	}

	/**
	 * @brief The vanilla sky's colour in a direction above the horizon: the weather's gradient from its horizon to its
	 * upper sky colour, covered by its cloud layers' colour as far as they cover the sky.
	 * @return Linear radiance; zero indoors.
	 */
	float3 WeatherSkyRadiance(float3 direction)
	{
		const float4 upper = SharedData::realRainSettings.SkyUpper;
		if (upper.w <= 0.0)
			return 0.0;
		const float4 cloud = SharedData::realRainSettings.CloudColor;
		const float3 sky = lerp(SharedData::realRainSettings.SkyHorizon.rgb, upper.rgb, smoothstep(0.0, 0.5, direction.z));
		return ColorManagement::SceneToLinear(max(lerp(sky, cloud.rgb, cloud.w), 0.0));
	}

	/**
	 * @brief Sky and cloud radiance in a direction: Physical Sky's when it renders, otherwise the weather's sky colours.
	 * @return Linear radiance; zero when neither is available.
	 */
	float3 SkyRadiance(float3 direction, SamplerState samp)
	{
#if defined(PHYSICAL_SKY)
		if (SharedData::physSkyData.enabled)
			return PhysicalSkyRadiance(direction, samp);
#endif
		return WeatherSkyRadiance(direction);
	}

	static const float ViewRingSine = 0.5;  // sin(30 degrees): elevation of the ring averaged into a drop's view of the sky

	/**
	 * @brief Light a sub-pixel drop passes on from behind: the sky and cloud above the horizon, and the ground below. A
	 * drop passes on the average of its wide inverted view, so the sky part is a mean of the zenith and a ring 30 degrees
	 * up across the half of the sky it faces; a single sample would make drops vanish wherever that one spot of sky is
	 * dark. The ground is lit by the same sky: its albedo times the cosine-weighted mean of those samples. The sky is
	 * Physical Sky's when it renders, otherwise the weather's sky colours; without either (indoors) the ambient-based
	 * SkyLight.
	 * @param direction View direction through the drop.
	 * @return Linear radiance.
	 */
	float3 BackgroundLight(float3 direction, SamplerState samp)
	{
		const float3 zenith = SkyRadiance(float3(0.0, 0.0, 1.0), samp);
		if (all(zenith <= 0.0))
			return SkyLight(direction);
		// The ring spans the facing half for a level view and closes to a full circle looking straight up or down
		const float horizontal = length(direction.xy);
		const float facing = horizontal > 1e-3 ? atan2(direction.y, direction.x) : 0.0;
		const float spread = lerp(3.14159265, 0.5 * 3.14159265, horizontal);
		const float ringCosine = sqrt(1.0 - ViewRingSine * ViewRingSine);
		float3 ring = 0.0;
		[unroll] for (int k = 0; k < 4; ++k)
		{
			const float azimuth = facing + (k - 1.5) * 0.5 * spread;
			ring += SkyRadiance(float3(ringCosine * cos(azimuth), ringCosine * sin(azimuth), ViewRingSine), samp);
		}
		const float3 sky = (zenith + ring) * 0.2;
		// Irradiance / pi on level ground: each sample weighted by the sine of its elevation
		const float3 ground = GroundAlbedo * (zenith + ViewRingSine * ring) / (1.0 + 4.0 * ViewRingSine);
		return lerp(ground, sky, smoothstep(-HorizonBlend, HorizonBlend, direction.z));
	}

	// Asymmetry of the Henyey-Greenstein lobe fitted to light refracted through a drop. The diffraction peak, within a
	// degree of the light, is left out: it sits inside the light's own glare
	static const float ForwardLobe = 0.8;

	/**
	 * @brief Drop phase function, per steradian. Reflection off a sphere scatters evenly in all directions; refraction
	 * sends light forward.
	 * @param cosTheta Cosine of the scattering angle: 1 when the light is straight behind the drop.
	 */
	float DropPhase(float cosTheta)
	{
		static const float g = ForwardLobe;
		const float lobe = (1.0 - g * g) / (4.0 * 3.14159265 * pow(max(1.0 + g * g - 2.0 * g * cosTheta, 1e-4), 1.5));
		return MeanReflectance / (4.0 * 3.14159265) + MeanTransmittance * lobe;
	}

	// The rain's light list: the brightest scene lights at the camera, picked each frame by
	// RealRain::SelectRainLights from the engine's lights, so the drops are lit without Light Limit Fix
	static const uint MaxLights = 8;  // Mirrors RealRain::kMaxRainLights
	// Smallest falloff softening, game units^2 (~10 cm): keeps lights with no size from blowing up in drops passing
	// through them. Mirrors RealRain::kMinLightSoftening
	static const float MinLightDistanceSq = 49.0;
	// Mirrors LightLimitFix::SCALED_UNITS_SQ (0.8 m^2 in game units), so the drops match its inverse-square lights
	static const float ScaledUnitsSq = 0.8 * METRES_TO_UNITS * METRES_TO_UNITS;

	/** @brief A light from the rain's list. */
	struct DropLightSource
	{
		float3 position;  ///< Camera-relative, game units, from the camera this shader draws with
		float softening;  ///< Squared softening of its falloff, game units^2
		float3 color;     ///< Linear colour times fade
	};

	DropLightSource GetLight(uint index)
	{
		DropLightSource light;
		const float4 position = SharedData::realRainSettings.LightPosition[index];
		const float4 color = SharedData::realRainSettings.LightColor[index];
		light.position = position.xyz - FrameBuffer::CameraPosAdjust.xyz;
		light.softening = position.w;
		light.color = ColorManagement::SceneToLinear(color.rgb) * color.w;
		return light;
	}

	/**
	 * @brief A light's falloff at a drop: Light Limit Fix's inverse-square core without the game's radius cut-off, so the
	 * light reaches drops at any distance, as real light does. Surfaces keep the game's falloff.
	 */
	float DropAttenuation(DropLightSource light, float distanceSq)
	{
		return ScaledUnitsSq / (distanceSq + light.softening);
	}

	/**
	 * @brief Exact integral of DropAttenuation along the view ray from s0 to s1, game units.
	 * @param sc Ray distance of the closest approach to the light.
	 * @param h2 Squared distance of the light from the ray.
	 */
	float AttenuationIntegral(DropLightSource light, float s0, float s1, float sc, float h2)
	{
		const float a = sqrt(h2 + light.softening);
		return ScaledUnitsSq * (atan((s1 - sc) / a) - atan((s0 - sc) / a)) / a;
	}

	static const uint MaxRayLights = 4;  // Lights kept per pixel for the drops drawn one by one along its ray

	/** @brief The lights that light a stretch of view ray most, for its drops drawn one by one. */
	struct RayLights
	{
		uint count;
		uint index[MaxRayLights];
	};

	/**
	 * @brief Mean radiance of drops spread evenly along the view ray from t0 to t1 (game units from the camera), lit by
	 * every light in the rain's list. Also picks the MaxRayLights lights that contribute most, for PointLightAt.
	 * @return Linear radiance.
	 */
	float3 PointLightAlongRay(float3 direction, float t0, float t1, out RayLights picked)
	{
		picked.count = 0;
		float pickedWeight[MaxRayLights];
		[unroll] for (uint n = 0; n < MaxRayLights; ++n)
		{
			picked.index[n] = 0;
			pickedWeight[n] = 0.0;
		}
		const uint count = min(SharedData::realRainSettings.LightCount, MaxLights);
		if (t1 <= t0 || count == 0)
			return 0.0;
		float3 sum = 0.0;
		[loop] for (uint i = 0; i < count; ++i)
		{
			const DropLightSource light = GetLight(i);
			const float sc = dot(light.position, direction);
			const float h2 = max(dot(light.position, light.position) - sc * sc, 0.0);
			const float cosTheta = dot(normalize(light.position - direction * clamp(sc, t0, t1)), direction);
			const float3 contribution = light.color * (AttenuationIntegral(light, t0, t1, sc, h2) * DropPhase(cosTheta));
			sum += contribution;
			// Keep the strongest: replace the weakest kept light, through fixed indices so the loops stay loops
			const float weight = dot(contribution, 1.0);
			uint weakest = 0;
			[unroll] for (uint m = 1; m < MaxRayLights; ++m)
				weakest = pickedWeight[m] < pickedWeight[weakest] ? m : weakest;
			if (weight > 0.0 && (picked.count < MaxRayLights || weight > pickedWeight[weakest])) {
				const uint slot = picked.count < MaxRayLights ? picked.count : weakest;
				[unroll] for (uint m = 0; m < MaxRayLights; ++m)
				{
					if (m == slot) {
						picked.index[m] = i;
						pickedWeight[m] = weight;
					}
				}
				picked.count = min(picked.count + 1, MaxRayLights);
			}
		}
		// A game light's colour times its attenuation is irradiance / pi, the radiance of a white diffuse surface
		return sum * (3.14159265 / (t1 - t0));
	}

	/**
	 * @brief Radiance of one drop at distance t along the view ray (game units from the camera), lit by the picked
	 * lights.
	 * @return Linear radiance.
	 */
	float3 PointLightAt(RayLights lights, float3 direction, float t)
	{
		const float3 position = direction * t;
		float3 sum = 0.0;
		for (uint n = 0; n < lights.count; ++n) {
			const DropLightSource light = GetLight(lights.index[n]);
			const float3 toLight = light.position - position;
			const float distanceSq = dot(toLight, toLight);
			sum += light.color * (DropAttenuation(light, distanceSq) * DropPhase(dot(toLight, direction) * rsqrt(max(distanceSq, 1e-6))));
		}
		return sum * 3.14159265;
	}
}

#endif
