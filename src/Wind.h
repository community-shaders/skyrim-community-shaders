#pragma once

/**
 * @brief Shared wind state, one value set per frame, for every feature that needs wind.
 *
 * Core service, not a toggleable feature. It reads the weather's wind and publishes it in SharedDataCB
 * (see Common/Wind.hlsli for the shader side) and through Wind::Get() for C++ callers.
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
	};

	/** @brief Reads the sky once for this frame. Called from State::UpdateSharedData; safe to call repeatedly in a frame. */
	void Update(uint32_t a_frameCount);

	/** @brief The state of the current frame. Zero wind (direction +X) before the first update or without a sky. */
	[[nodiscard]] const Ambient& Get();

	/** @brief How stormy a weather is, 0 calm to 1 storm: the larger of its type and its own wind speed. */
	[[nodiscard]] float GetStorminess(const RE::TESWeather* a_weather);
}
