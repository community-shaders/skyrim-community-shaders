#include "Wind.h"

#include "Globals.h"
#include "State.h"

namespace Wind
{
	namespace
	{
		StormTuning tuning{};
		GustTuning gustTuning{};
		Ambient current{};
		double lastSeconds = 0.0;

		// The engine jumps Sky::windAngle on a weather change; consumers get it turned over a few seconds instead.
		constexpr float kTurnSeconds = 1.5f;
		float smoothAngle = 0.0f;
		double angleSeconds = -1.0;

		uint32_t Hash(uint32_t x)
		{
			x ^= x >> 16;
			x *= 0x7feb352dU;
			x ^= x >> 15;
			x *= 0x846ca68bU;
			x ^= x >> 16;
			return x;
		}

		float Rand01(uint32_t n, uint32_t salt)
		{
			return static_cast<float>(Hash(n * 2654435761U + salt * 40503U) >> 8) * (1.0f / 16777216.0f);
		}

		float SmoothStep(float a, float b, float x)
		{
			const float t = std::clamp((x - a) / (b - a), 0.0f, 1.0f);
			return t * t * (3.0f - 2.0f * t);
		}

		// A pure function of time, so repeated calls in one frame agree. Time is cut into slots; each slot holds at
		// most one gust whose start, length and strength come from a hash of the slot number. Storminess makes
		// gusts more likely and stronger.
		float GustAt(double a_seconds, float a_storminess)
		{
			const double slotLength = 14.0 / std::clamp(gustTuning.frequency, 0.1f, 8.0f);
			const double slot = std::floor(a_seconds / slotLength);
			const auto n = static_cast<uint32_t>(static_cast<int64_t>(slot));
			const float local = static_cast<float>(a_seconds - slot * slotLength);

			// Soft edge, so a gust fades in or out when storminess moves the chance, instead of popping. The mean chance is unchanged.
			const float presence = std::clamp((std::lerp(0.5f, 0.9f, a_storminess) + 0.05f - Rand01(n, 1)) / 0.1f, 0.0f, 1.0f);
			if (presence <= 0.0f)
				return 0.0f;
			// Storm gusts last longer (up to about 3/4 of a slot, against 0.3-0.6 in calm weather), so a storm is mostly gusts.
			const float duration = static_cast<float>(slotLength) * std::lerp(std::lerp(0.3f, 0.4f, a_storminess), std::lerp(0.6f, 0.75f, a_storminess), Rand01(n, 2));
			const float start = (static_cast<float>(slotLength) - duration) * Rand01(n, 3);
			const float x = (local - start) / duration;
			if (x < 0.0f || x > 1.0f)
				return 0.0f;

			const float envelope = x < 0.2f ? SmoothStep(0.0f, 0.2f, x) : (x > 0.5f ? 1.0f - SmoothStep(0.5f, 1.0f, x) : 1.0f);
			return envelope * presence * GetGustPeak(a_storminess) * std::lerp(0.7f, 1.0f, Rand01(n, 4));
		}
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

	void SetGustTuning(const GustTuning& a_tuning)
	{
		gustTuning = a_tuning;
	}

	float GetGustPeak(float a_storminess)
	{
		return std::lerp(0.5f, 1.0f, std::clamp(a_storminess, 0.0f, 1.0f));
	}

	float GetGustAtOffset(float a_offsetSeconds)
	{
		return GustAt(lastSeconds + static_cast<double>(a_offsetSeconds), current.storminess);
	}

	void Update()
	{
		Ambient next{};
		if (auto sky = globals::game::sky) {
			const float angle = std::isfinite(sky->windAngle) ? sky->windAngle : 0.0f;
			next.angle = angle;
			next.speed = std::isfinite(sky->windSpeed) ? std::clamp(sky->windSpeed, 0.0f, 1.0f) : 0.0f;
			const float weatherPct = std::clamp(sky->currentWeatherPct, 0.0f, 1.0f);
			const auto rainOf = [](const RE::TESWeather* a_weather) {
				return a_weather && a_weather->data.flags.any(RE::TESWeather::WeatherDataFlag::kRainy) ? 1.0f : 0.0f;
			};
			next.rain = sky->lastWeather ? rainOf(sky->currentWeather) * weatherPct + rainOf(sky->lastWeather) * (1.0f - weatherPct) : rainOf(sky->currentWeather);
			next.storminess = sky->lastWeather ?
			                      GetStorminess(sky->currentWeather) * weatherPct + GetStorminess(sky->lastWeather) * (1.0f - weatherPct) :
			                      GetStorminess(sky->currentWeather);
		}
		// CS's pause-aware clock: gusts stop while the game is paused (menus, console, loading).
		const double seconds = globals::state ? static_cast<double>(globals::state->timer) : 0.0;
		lastSeconds = seconds;

		// Shortest way round, by the pause-aware time since the last update (0 for a second call in the same frame).
		const double step = seconds - angleSeconds;
		if (angleSeconds < 0.0 || step < 0.0 || step > 1.0)
			smoothAngle = next.angle;
		else
			smoothAngle += std::remainder(next.angle - smoothAngle, 6.2831853f) * (1.0f - std::exp(-static_cast<float>(step) / kTurnSeconds));
		angleSeconds = seconds;
		next.angle = smoothAngle;
		next.direction = { std::cos(smoothAngle), std::sin(smoothAngle) };

		next.gust = GustAt(seconds, next.storminess);
		current = next;
	}

	const Ambient& Get()
	{
		return current;
	}
}
