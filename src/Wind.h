#pragma once

/**
 * @brief Shared wind state, one value set per frame, for every feature that needs wind.
 *
 * Core service, not a toggleable feature. It reads the weather's wind and publishes it through Wind::Get()
 * for C++ callers. Shaders get it from the features that use it, in their own constant buffers.
 *
 * Direction convention: Sky::windAngle is counter-clockwise from +X, and the engine moves rain and snow
 * along (cos a, sin a). Every wind consumer uses that same direction.
 */
namespace Wind
{
	struct Ambient
	{
		float2 direction{ 1.0f, 0.0f };  // unit vector, (cos a, sin a)
		float angle = 0.0f;              // radians, Sky::windAngle
		float speed = 0.0f;              // 0-1, Sky::windSpeed
		float storminess = 0.0f;         // 0 calm to 1 storm, blended across weather changes
		float rain = 0.0f;               // 0-1: how rainy the weather is (a rainy weather counts 1), blended across weather changes
		float gust = 0.0f;               // 0-1 slow gust envelope: rises over a second or two, holds, fades. Rarer and weaker in calm weather
	};

	/** @brief How the weather maps to storminess. The defaults match Tree Wind's; Tree Wind passes its own settings for now. */
	struct StormTuning
	{
		float rainy = 1.0f;      // storminess of a rainy weather
		float snow = 0.85f;      // ... a snowy weather
		float cloudy = 0.35f;    // ... a cloudy weather
		float windCalm = 0.15f;  // weather wind speed (0-1) at or below which wind adds no storminess
		float windStorm = 0.6f;  // ... at or above which it counts as a full storm
	};

	void SetStormTuning(const StormTuning& a_tuning);

	/** @brief How often gusts come. 1 = about one gust slot every 14 s; 2 = twice as often. Clamped to 0.1-8. */
	struct GustTuning
	{
		float frequency = 1.0f;
	};

	void SetGustTuning(const GustTuning& a_tuning);

	/** @brief The strongest a gust gets at this storminess, 0-1 (0.5 in calm weather, 1.0 in a full storm), before the per-gust random 0.7-1.0. */
	[[nodiscard]] float GetGustPeak(float a_storminess);

	/** @brief The gust value (0-1) at now + a_offsetSeconds, for the current storminess. Lets a consumer shift a gust in time, e.g. to sweep it across the land as a front. */
	[[nodiscard]] float GetGustAtOffset(float a_offsetSeconds);

	/** @brief Reads the sky and refreshes the state. Cheap; called by State::UpdateSharedData every frame and by any consumer that needs it first. */
	void Update();

	/** @brief The state of the current frame. Zero wind (direction +X) before the first update or without a sky. */
	[[nodiscard]] const Ambient& Get();

	/** @brief How stormy a weather is, 0 calm to 1 storm: the larger of its type and its own wind speed. */
	[[nodiscard]] float GetStorminess(const RE::TESWeather* a_weather);

}
