#include "Wind.h"

#include "Globals.h"

namespace Wind
{
	namespace
	{
		StormTuning tuning{};
		Ambient current{};
	}

	float GetStorminess(const RE::TESWeather* a_weather)
	{
		if (!a_weather)
			return 0.0f;

		// Vanilla weather wind barely differs between clear and storm, so the weather type counts too
		using Flag = RE::TESWeather::WeatherDataFlag;
		float typeStorminess = 0.0f;
		if (a_weather->data.flags.any(Flag::kRainy))
			typeStorminess = tuning.rainy;
		else if (a_weather->data.flags.any(Flag::kSnow))
			typeStorminess = tuning.snow;
		else if (a_weather->data.flags.any(Flag::kCloudy))
			typeStorminess = tuning.cloudy;

		const float wind = static_cast<float>(a_weather->data.windSpeed) / 255.0f;
		const float windStorminess = std::clamp((wind - tuning.windCalm) / std::max(tuning.windStorm - tuning.windCalm, 0.01f), 0.0f, 1.0f);
		return std::clamp(std::max(typeStorminess, windStorminess), 0.0f, 1.0f);
	}

	void SetStormTuning(const StormTuning& a_tuning)
	{
		tuning = a_tuning;
	}

	void Update()
	{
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
