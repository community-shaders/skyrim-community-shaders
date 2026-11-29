#include "Wind.h"

#include "Globals.h"

namespace Wind
{
	namespace
	{
		// Same values as the Tree Wind defaults. Tree Wind moves onto this service in a later change.
		constexpr float kStormTypeRainy = 1.0f;
		constexpr float kStormTypeSnow = 0.85f;
		constexpr float kStormTypeCloudy = 0.35f;
		constexpr float kWindCalm = 0.15f;
		constexpr float kWindStorm = 0.6f;

		Ambient current{};
		uint32_t lastFrame = UINT32_MAX;
	}

	float GetStorminess(const RE::TESWeather* a_weather)
	{
		if (!a_weather)
			return 0.0f;

		// Vanilla weather wind barely differs between clear and storm, so the weather type counts too
		using Flag = RE::TESWeather::WeatherDataFlag;
		float typeStorminess = 0.0f;
		if (a_weather->data.flags.any(Flag::kRainy))
			typeStorminess = kStormTypeRainy;
		else if (a_weather->data.flags.any(Flag::kSnow))
			typeStorminess = kStormTypeSnow;
		else if (a_weather->data.flags.any(Flag::kCloudy))
			typeStorminess = kStormTypeCloudy;

		const float wind = static_cast<float>(a_weather->data.windSpeed) / 255.0f;
		const float windStorminess = std::clamp((wind - kWindCalm) / (kWindStorm - kWindCalm), 0.0f, 1.0f);
		return std::clamp(std::max(typeStorminess, windStorminess), 0.0f, 1.0f);
	}

	void Update(uint32_t a_frameCount)
	{
		if (a_frameCount == lastFrame)
			return;
		lastFrame = a_frameCount;

		Ambient next{};
		if (auto sky = globals::game::sky) {
			const float angle = std::isfinite(sky->windAngle) ? sky->windAngle : 0.0f;
			next.angle = angle;
			next.direction = { std::cos(angle), std::sin(angle) };
			next.speed = std::isfinite(sky->windSpeed) ? std::clamp(sky->windSpeed, 0.0f, 1.0f) : 0.0f;
			const float weatherPct = std::clamp(sky->currentWeatherPct, 0.0f, 1.0f);
			next.storminess = sky->lastWeather ?
			                      GetStorminess(sky->currentWeather) * weatherPct + GetStorminess(sky->lastWeather) * (1.0f - weatherPct) :
			                      GetStorminess(sky->currentWeather);
		}
		current = next;
	}

	const Ambient& Get()
	{
		return current;
	}
}
