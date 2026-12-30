#include "Wind.h"

#include "Globals.h"
#include "State.h"

namespace Wind
{
	namespace
	{
		std::optional<Weather> ReadWeather(const RE::TESWeather* a_weather)
		{
			if (!a_weather)
				return std::nullopt;
			using Flag = RE::TESWeather::WeatherDataFlag;
			const auto& data = a_weather->data;
			return Weather{
				.windSpeed = static_cast<float>(data.windSpeed) / 255.0f,
				.rainy = data.flags.any(Flag::kRainy),
				.snowy = data.flags.any(Flag::kSnow),
				.cloudy = data.flags.any(Flag::kCloudy)
			};
		}
	}

	void Update()
	{
		SkyState state{};
		if (const auto* sky = globals::game::sky) {
			state.windAngle = sky->windAngle;
			state.windSpeed = sky->windSpeed;
			state.weather = ReadWeather(sky->currentWeather);
			state.lastWeather = ReadWeather(sky->lastWeather);
			state.weatherPct = sky->currentWeatherPct;
		}
		// CS's pause-aware clock: gusts and shifts stop while the game is paused (menus, console, loading).
		Update(state, globals::state ? static_cast<double>(globals::state->timer) : 0.0);
	}
}
