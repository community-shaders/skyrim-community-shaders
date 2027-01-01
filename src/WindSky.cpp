#include "WindSky.h"

#include "Globals.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/PresentationClock.h"
#include "Snapshot/Publication.h"
#include "Utils/Zones.h"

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

	void Capture(Snapshot::Builder& a_builder)
	{
		DCLF_ZONE("CS.Wind.Capture");
		Block block{};
		if (const auto* sky = CS_ENGINE_READ(Sky, globals::game::sky)) {
			block.sky.windAngle = std::isfinite(sky->windAngle) ? sky->windAngle : 0.0f;
			block.sky.windSpeed = std::isfinite(sky->windSpeed) ? std::clamp(sky->windSpeed, 0.0f, 1.0f) : 0.0f;
			block.sky.weather = ReadWeather(sky->currentWeather);
			block.sky.lastWeather = ReadWeather(sky->lastWeather);
			block.sky.weatherPct = sky->currentWeatherPct;
		}
		a_builder.Set(block);
	}

	void Update()
	{
		const auto* block = Snapshot::CurrentBlock<Block>();
		const auto& snapshot = Snapshot::Current();
		// The clock stops while the game is paused, and moves on every render with motion interpolation.
		Update(block ? block->sky : SkyState{}, snapshot ? Snapshot::PresentationClock::GameTime(*snapshot) : 0.0);
	}
}
