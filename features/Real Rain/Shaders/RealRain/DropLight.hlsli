#ifndef REAL_RAIN_DROP_LIGHT_HLSLI
#define REAL_RAIN_DROP_LIGHT_HLSLI

// Light reaching the drops: the sky and ground behind them, and the scene's lights. Include after
// RealRain/Raindrop.hlsli and, when PHYSICAL_SKY is defined, after Common/PhysicalSky/Common.hlsli.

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
		float3 radiance = WeatherSkyRadiance(direction);
#if defined(PHYSICAL_SKY)
		if (SharedData::physSkyData.enabled)
			radiance = PhysicalSkyRadiance(direction, samp);
#endif
		return radiance;
	}

	static const float3 ZenithDirection = float3(1e-4, 0.0, 1.0);  // Just off vertical, where the sky lookup's azimuth, atan2(0, 0), is undefined

	static const float ViewRingSine = 0.5;  // sin(30 degrees): elevation of the ring averaged into a drop's view of the sky

	/**
	 * @brief Light a sub-pixel drop passes on from behind: the sky and cloud above the horizon, and the ground below. A
	 * drop passes on the average of its wide inverted view, so the sky part is a mean of the zenith and a ring 30 degrees
	 * up across the half of the sky it faces; a single sample would make drops vanish wherever that one spot of sky is
	 * dark. The ground is lit by the same sky: its albedo times the cosine-weighted mean of those samples. The sky is
	 * Physical Sky's when it renders, otherwise the weather's sky colours; without either (indoors) the ambient-based
	 * SkyLight.
	 * @param direction View direction through the drop.
	 * @param contrast Pushes the ground and sky apart around their mean; 1 is physical (Rain Contrast).
	 * @return Linear radiance.
	 */
	/**
	 * @brief A drop's sky share pushed away from an even mix by contrast, so its ground and sky move apart around their
	 * mean; above 1 it runs past both, darker than the ground and brighter than the sky.
	 */
	float ContrastShare(float skyShare, float contrast)
	{
		return 0.5 + (skyShare - 0.5) * contrast;
	}

	float3 BackgroundLight(float3 direction, SamplerState samp, float contrast = 1.0)
	{
		const float3 zenith = SkyRadiance(ZenithDirection, samp);
		if (all(zenith <= 0.0))
			return SkyLight(direction);
		// The ring spans the facing half for a level view and closes to a full circle looking straight up or down
		const float horizontal = length(direction.xy);
		const float facing = horizontal > 1e-3 ? atan2(direction.y, direction.x) : 0.0;
		const float spread = lerp(Math::PI, 0.5 * Math::PI, horizontal);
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
		return max(lerp(ground, sky, ContrastShare(smoothstep(-HorizonBlend, HorizonBlend, direction.z), contrast)), 0.0);
	}

	// Drop sky table: a sub-pixel drop's light (BackgroundLight transmitted from behind plus reflected from in front) for
	// every view direction, drawn once a frame by DropSkyLight.hlsl so the shells and curtains read it in one lookup. It
	// changes only with the sky, so a coarse grid holds it. Rows are spaced by the square root of the height, so they
	// crowd around the horizon, where the light turns from ground to sky within HorizonBlend
	static const uint SkyTableWidth = 64;   // Mirrors kSkyTableWidth
	static const uint SkyTableHeight = 32;  // Mirrors kSkyTableHeight
	static const uint2 SkyTableSize = uint2(SkyTableWidth, SkyTableHeight);

	/** @brief Table coordinate of a view direction: x wraps with the azimuth, y runs from straight down to straight up. */
	float2 SkyTableCoord(float3 direction)
	{
		const float u = atan2(direction.y, direction.x) / Math::TAU;
		const float v = 0.5 + 0.5 * sign(direction.z) * sqrt(abs(direction.z));
		return float2(frac(u), v);
	}

	/** @brief View direction at a table coordinate; inverse of SkyTableCoord. */
	float3 SkyTableDirection(float2 coord)
	{
		const float s = 2.0 * coord.y - 1.0;
		const float z = sign(s) * s * s;
		const float azimuth = coord.x * Math::TAU;
		const float horizontal = sqrt(saturate(1.0 - z * z));
		return float3(horizontal * cos(azimuth), horizontal * sin(azimuth), z);
	}

	/** @brief What DropSkyLight.hlsl stores: light transmitted from behind plus a little reflected from in front. */
	float3 DropSkyLightDirect(float3 direction, SamplerState samp)
	{
		return BackgroundLight(direction, samp) * MeanTransmittance + BackgroundLight(-direction, samp) * MeanReflectance;
	}

	/**
	 * @brief A sub-pixel drop's light from the drop sky table, bilinear: wrapped around the azimuth, clamped at the poles.
	 * Loads, not a sampler, so the wrap needs no sampler state.
	 */
	float3 DropSkyLight(Texture2D<float4> table, float3 direction)
	{
		const float2 texel = SkyTableCoord(direction) * SkyTableSize - 0.5;
		const float2 base = floor(texel);
		const float2 f = texel - base;
		const int2 size = int2(SkyTableSize);
		// base.x is at least -1, so one table width keeps it positive; the width is a power of two, so a mask wraps it
		const uint widthMask = SkyTableSize.x - 1u;
		const uint x0 = uint(int(base.x) + size.x) & widthMask, x1 = (x0 + 1u) & widthMask;
		const int y0 = clamp(int(base.y), 0, size.y - 1), y1 = clamp(int(base.y) + 1, 0, size.y - 1);
		const float3 bottom = lerp(table.Load(int3(x0, y0, 0)).rgb, table.Load(int3(x1, y0, 0)).rgb, f.x);
		const float3 top = lerp(table.Load(int3(x0, y1, 0)).rgb, table.Load(int3(x1, y1, 0)).rgb, f.x);
		return lerp(bottom, top, f.y);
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
		const float r = rsqrt(max(1.0 + g * g - 2.0 * g * cosTheta, 1e-4));
		const float lobe = (1.0 - g * g) / (4.0 * Math::PI) * (r * r * r);  // r^3 = (1 + g^2 - 2g cos)^-1.5
		return MeanReflectance / (4.0 * Math::PI) + MeanTransmittance * lobe;
	}

	// The rain's light list: the brightest scene lights at the camera, picked each frame by
	// RealRain::SelectRainLights from the engine's lights, so the drops are lit without Light Limit Fix
	static const uint MaxLights = 8;  // Mirrors RainModel::LightList::kMaxLights
	// Smallest falloff softening, game units^2 (~10 cm): keeps lights with no size from blowing up in drops passing
	// through them. Mirrors RealRain::kMinLightSoftening
	static const float MinLightDistanceSq = 49.0;
	// The same as SCALED_UNITS_SQ in LightLimitFix/Attenuation.hlsli (0.8 m^2 in game units), so the drops match its inverse-square lights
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

	static const uint MaxRayLights = 4;  // Lights kept per pixel for the drops drawn one by one along its ray
	static const uint IndexBits = 3;     // Bits per picked light's index: MaxLights fits
	static const uint IndexMask = (1u << IndexBits) - 1u;
	// A picked light hands its drops over to the mean as its weight nears the strongest light left out, reaching it at
	// this share above, so lights fade in and out of the picks instead of popping where two trade places
	static const float RayLightFade = 1.0;

	/** @brief The lights that light a stretch of view ray most, for its drops drawn one by one. */
	struct RayLights
	{
		uint count;
		uint indices;               ///< Each picked light's index in the rain's list, IndexBits apiece
		float share[MaxRayLights];  ///< Share of each picked light the drawn drops take at their own depth
		float3 rest;                ///< Mean radiance of the light the drawn drops don't take one by one: the unpicked lights, and the picked ones' other share
	};

	/**
	 * @brief Mean radiance of drops spread evenly along two back-to-back stretches of the view ray, t0 to t1 and t1 to t2
	 * (game units from the camera), lit by every light in the rain's list. One pass serves both: each light's closest
	 * approach is found once, and the stretches share the arctangent at t1. Also picks the MaxRayLights lights that
	 * contribute most to the first stretch, for PointLightAt.
	 *
	 * Each light's share is the exact integral of DropAttenuation along the stretch: with sc the ray distance of the
	 * closest approach and a^2 the light's squared distance from the ray plus its softening, ScaledUnitsSq * atan((s -
	 * sc) / a) / a, taken between the stretch's ends.
	 * @param farMean Mean radiance from t1 to t2; 0 where t2 <= t1.
	 * @return Mean radiance from t0 to t1, linear.
	 */
	float3 PointLightAlongRays(float3 direction, float t0, float t1, float t2, out RayLights picked, out float3 farMean)
	{
		farMean = 0.0;
		picked.count = 0;
		picked.indices = 0;
		picked.rest = 0.0;
		// Rows and components rather than arrays, read and written through fixed indices only, so they stay in registers:
		// an array read by a variable index goes to indexable memory
		float4x3 pickedLight = 0.0;
		float4 pickedWeight = 0.0;  // Each picked light's weight, dot(pickedLight[n], 1)
		[unroll] for (uint n = 0; n < MaxRayLights; ++n)
			picked.share[n] = 0.0;
		const uint count = min(SharedData::realRainSettings.LightCount, MaxLights);
		if (t1 <= t0 || count == 0)
			return 0.0;
		const bool hasFar = t2 > t1;
		float3 sum = 0.0;
		float3 farSum = 0.0;
		float leftOut = 0.0;  // Weight of the strongest light not picked
		[loop] for (uint i = 0; i < count; ++i)
		{
			const DropLightSource light = GetLight(i);
			const float sc = dot(light.position, direction);
			const float h2 = max(dot(light.position, light.position) - sc * sc, 0.0);
			const float a = sqrt(h2 + light.softening);
			const float atMiddle = atan((t1 - sc) / a);
			// Cosines to the light from its nearest point on each stretch. The floor keeps a light lying on the ray finite,
			// at a right angle, where normalize would divide by zero
			const float3 toLight = light.position - direction * clamp(sc, t0, t1);
			const float cosTheta = dot(toLight, direction) * rsqrt(max(dot(toLight, toLight), 1e-12));
			const float3 contribution = light.color * (ScaledUnitsSq * (atMiddle - atan((t0 - sc) / a)) / a * DropPhase(cosTheta));
			sum += contribution;
			[branch] if (hasFar)
			{
				const float3 toFarLight = light.position - direction * clamp(sc, t1, t2);
				const float farCos = dot(toFarLight, direction) * rsqrt(max(dot(toFarLight, toFarLight), 1e-12));
				farSum += light.color * (ScaledUnitsSq * (atan((t2 - sc) / a) - atMiddle) / a * DropPhase(farCos));
			}
			// Keep the strongest: replace the weakest kept light, through fixed indices so the loops stay loops
			const float weight = dot(contribution, 1.0);
			uint weakest = 0;
			float weakestWeight = pickedWeight[0];
			[unroll] for (uint m = 1; m < MaxRayLights; ++m)
			{
				if (pickedWeight[m] < weakestWeight) {
					weakest = m;
					weakestWeight = pickedWeight[m];
				}
			}
			if (weight > 0.0 && (picked.count < MaxRayLights || weight > weakestWeight)) {
				const uint slot = picked.count < MaxRayLights ? picked.count : weakest;
				picked.indices = (picked.indices & ~(IndexMask << (IndexBits * slot))) | (i << (IndexBits * slot));
				if (picked.count == MaxRayLights)
					leftOut = max(leftOut, weakestWeight);
				[unroll] for (uint m = 0; m < MaxRayLights; ++m)
				{
					if (m == slot) {
						pickedLight[m] = contribution;
						pickedWeight[m] = weight;
					}
				}
				picked.count = min(picked.count + 1, MaxRayLights);
			} else {
				leftOut = max(leftOut, weight);
			}
		}
		// A game light's colour times its attenuation is irradiance / pi, the radiance of a white diffuse surface
		const float scale = Math::PI / (t1 - t0);
		float3 drawn = 0.0;
		[unroll] for (uint k = 0; k < MaxRayLights; ++k)
		{
			const float above = leftOut > 0.0 ? (pickedWeight[k] / leftOut - 1.0) / RayLightFade : 1.0;
			picked.share[k] = k < picked.count ? smoothstep(0.0, 1.0, above) : 0.0;
			drawn += picked.share[k] * pickedLight[k];
		}
		picked.rest = max(sum - drawn, 0.0) * scale;
		if (hasFar)
			farMean = farSum * (Math::PI / (t2 - t1));
		return sum * scale;
	}

	/**
	 * @brief Radiance of one drop at distance t along the view ray (game units from the camera), lit by each picked
	 * light's share; add the RayLights' rest for the light the drop takes as the mean.
	 * @return Linear radiance.
	 */
	float3 PointLightAt(RayLights lights, float3 direction, float t)
	{
		const float3 position = direction * t;
		float3 sum = 0.0;
		for (uint n = 0; n < lights.count; ++n) {
			const DropLightSource light = GetLight((lights.indices >> (IndexBits * n)) & IndexMask);
			const float3 toLight = light.position - position;
			const float distanceSq = dot(toLight, toLight);
			sum += lights.share[n] * light.color * (DropAttenuation(light, distanceSq) * DropPhase(dot(toLight, direction) * rsqrt(max(distanceSq, 1e-6))));
		}
		return sum * Math::PI;
	}
}

#endif
