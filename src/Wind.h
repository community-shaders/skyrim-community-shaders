#pragma once

#include "Snapshot/FrameSnapshot.h"

/**
 * @brief Shared wind state, one value set per frame, for every feature that needs wind.
 *
 * Core service, not a toggleable feature. It computes the wind on the render thread from the weather's wind in the
 * adopted snapshot (Wind::Block) and publishes it through Wind::Get() for C++ callers. Shaders get it from the features that use it, in their own constant buffers.
 *
 * Direction convention: Sky::windAngle is counter-clockwise from +X, and the engine moves rain and snow
 * along (cos a, sin a). Every wind consumer uses that same direction.
 *
 * In storms the service can shift the wind on top of the weather's: a constant wander (turbulence), bigger turns
 * during some gusts, and brief lulls. The engine's own wind (Sky) is never changed; only readers of Wind::Get() follow.
 * direction/angle/speed are the shifted wind smoothed for foliage; raw* are the unsmoothed shift for snow and rain;
 * base* are the weather's wind,
 * turned over a few seconds when the engine jumps it.
 */
namespace Wind
{
	/** @brief The sky's wind and the two weathers' wind data, captured on the game thread. Update reads only this and the snapshot's clock. */
	struct Block
	{
		static constexpr Snapshot::BlockId kId = Snapshot::BlockId::Wind;

		/** @brief What GetStorminess reads of a weather. */
		struct Weather
		{
			bool present = false;
			bool rainy = false;
			bool snow = false;
			bool cloudy = false;
			std::uint8_t windSpeed = 0;  // TESWeather::data.windSpeed, 0-255
			bool operator==(const Weather&) const = default;
		};

		float windSpeed = 0.0f;   // Sky::windSpeed, 0-1
		float windAngle = 0.0f;   // Sky::windAngle, radians
		float weatherPct = 1.0f;  // Sky::currentWeatherPct, clamped to 0-1
		Weather current{};
		Weather last{};
		bool operator==(const Block&) const = default;
	};

	/** @brief Fills the block from the sky. Registered with Snapshot::RegisterCapture. Game thread. */
	void Capture(Snapshot::Builder& a_builder);

	struct Ambient
	{
		float2 direction{ 1.0f, 0.0f };  // unit vector, (cos a, sin a); shifted wind, smoothed
		float angle = 0.0f;              // radians; shifted wind, smoothed
		float speed = 0.0f;              // 0-1; shifted wind, smoothed
		float storminess = 0.0f;         // 0 calm to 1 storm, blended across weather changes
		float rain = 0.0f;               // 0-1: how rainy the weather is (a rainy weather counts 1), blended across weather changes
		float snow = 0.0f;               // 0-1: how snowy the weather is, blended the same way
		float gust = 0.0f;               // 0-1 slow gust envelope: rises over a second or two, holds, fades. Rarer and weaker in calm weather

		float2 baseDirection{ 1.0f, 0.0f };  // the weather's wind (Sky::windAngle), unshifted
		float baseAngle = 0.0f;
		float baseSpeed = 0.0f;             // Sky::windSpeed, 0-1
		float2 rawDirection{ 1.0f, 0.0f };  // shifted wind, unsmoothed (snaps), for snow and rain
		float rawAngleOffset = 0.0f;        // radians from the base direction, unsmoothed
		float rawSpeedScale = 1.0f;         // speed multiplier on the base speed, unsmoothed (can exceed 1/base)
		float turn = 0.0f;                  // 0-1 envelope of the gust turn now (readout)
	};

	/** @brief How the weather maps to storminess. The defaults match Tree Wind's; Tree Wind passes its own settings for now. */
	struct StormTuning
	{
		float rainy = 1.0f;      // storminess of a rainy weather
		float snow = 0.85f;      // ... a snowy weather
		float cloudy = 0.35f;    // ... a cloudy weather
		float windCalm = 0.15f;  // weather wind speed (0-1) at or below which wind adds no storminess
		float windStorm = 0.6f;  // ... at or above which it counts as a full storm

		bool operator==(const StormTuning&) const = default;
	};

	void SetStormTuning(const StormTuning& a_tuning);

	/** @brief How often gusts come. 1 = about one gust slot every 14 s; 2 = twice as often. Clamped to 0.1-8. */
	struct GustTuning
	{
		float frequency = 1.0f;

		bool operator==(const GustTuning&) const = default;
	};

	void SetGustTuning(const GustTuning& a_tuning);

	/**
	 * @brief Storm wind shifts. Only rainy weather and windy snow shift; calm and cloudy weather never do.
	 * Off until a caller sets it; the Wind settings page sets it from its Wind Shifts setting (on by default).
	 */
	struct ShiftTuning
	{
		bool enabled = false;
		float turbulence = 1.0f;  // constant wander of direction and speed, 0-2 (1 = about +/-20 degrees in a blizzard)
		float turnChance = 1.0f;  // 0-2: scales the chance a gust turns the wind (1 = 25% of rain gusts, 50% of snowstorm gusts)
		float maxAngle = 110.0f;  // degrees, the largest gust turn
		float snapMix = 0.3f;     // 0-1: share of turn edges that snap (about 0.3-0.6 s) instead of ramping (about 1.5-4 s)
		float lulls = 1.0f;       // 0-2: how often the wind briefly drops
		float smoothing = 0.2f;   // seconds: how far grass and trees lag behind the shift

		bool operator==(const ShiftTuning&) const = default;
	};

	void SetShiftTuning(const ShiftTuning& a_tuning);

	/** @brief The strongest a gust gets at this storminess, 0-1 (0.5 in calm weather, 1.0 in a full storm), before the per-gust random 0.7-1.0. */
	[[nodiscard]] float GetGustPeak(float a_storminess);

	/** @brief The gust value (0-1) at now + a_offsetSeconds, for the current storminess. Lets a consumer shift a gust in time, e.g. to sweep it across the land as a front. */
	[[nodiscard]] float GetGustAtOffset(float a_offsetSeconds);

	/** @brief The grass gust front reaches the camera this many seconds late; 0 (the default) with no front. */
	void SetCameraGustDelay(float a_seconds);

	/** @brief The gust (0-1) at the camera now, in step with the grass around it. */
	[[nodiscard]] float GetCameraGust();

	/** @brief Refreshes the state when the game time shown has moved (every render with motion interpolation, else once per new snapshot), or when a tuning changed. Called by State::UpdateSharedData every frame and by any consumer that needs it first. Render thread. */
	void Update();

	/** @brief The pause-aware game time the current state was computed for, in seconds: the render's (Snapshot::PresentationClock::GameTime). */
	[[nodiscard]] double GetSeconds();

	/** @brief The state of the current frame. Zero wind (direction +X) before the first update or without a sky. */
	[[nodiscard]] const Ambient& Get();

	/** @brief How stormy a weather is, 0 calm to 1 storm: the larger of its type and its own wind speed. */
	[[nodiscard]] float GetStorminess(const Block::Weather& a_weather);

}
