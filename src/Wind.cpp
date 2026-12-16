#include "Wind.h"

#include "Features/DrawcallLimitFix/Diagnostics/Zones.h"
#include "Globals.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/PresentationClock.h"
#include "Snapshot/Publication.h"

namespace Wind
{
	namespace
	{
		StormTuning tuning{};
		GustTuning gustTuning{};
		ShiftTuning shiftTuning{};
		Ambient current{};
		double lastSeconds = 0.0;
		float cameraGustDelay = 0.0f;
		std::uint64_t updatedSnapshot = 0;  // the snapshot current was computed for
		bool tuningChanged = true;

		template <class T>
		void SetTuning(T& a_held, const T& a_new)
		{
			tuningChanged |= !(a_held == a_new);
			a_held = a_new;
		}

		// The engine jumps Sky::windAngle on a weather change; consumers get it turned over a few seconds instead.
		constexpr float kTurnSeconds = 1.5f;
		float smoothAngle = 0.0f;
		double angleSeconds = -1.0;

		// Smoothed shift for foliage, and the time it was last advanced (pause-aware seconds).
		float smoothAngleOffset = 0.0f;
		float smoothSpeedScale = 1.0f;
		double smoothSeconds = -1.0;

		constexpr float kDegToRad = 0.01745329f;
		constexpr float kMaxAngleOffset = 150.0f * kDegToRad;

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

		/** @brief Attack / hold / release envelope, 0-1, with smooth edges. */
		float Envelope(float a_t, float a_attack, float a_hold, float a_release)
		{
			if (a_t <= 0.0f || a_t >= a_attack + a_hold + a_release)
				return 0.0f;
			if (a_t < a_attack)
				return SmoothStep(0.0f, a_attack, a_t);
			if (a_t < a_attack + a_hold)
				return 1.0f;
			return 1.0f - SmoothStep(a_attack + a_hold, a_attack + a_hold + a_release, a_t);
		}

		struct GustSlot
		{
			uint32_t n = 0;
			double slotStart = 0.0;
			float presence = 0.0f;  // 0 = no gust in this slot
			float start = 0.0f;     // seconds from the slot start
			float duration = 0.0f;
		};

		double GustSlotLength()
		{
			return 14.0 / std::clamp(gustTuning.frequency, 0.1f, 8.0f);
		}

		// Each gust slot holds at most one gust whose start, length and strength come from a hash of the slot number.
		GustSlot GetGustSlot(double a_slot, float a_storminess)
		{
			const double slotLength = GustSlotLength();
			GustSlot s;
			s.n = static_cast<uint32_t>(static_cast<int64_t>(a_slot));
			s.slotStart = a_slot * slotLength;
			// Soft edge, so a gust fades in or out when storminess moves the chance, instead of popping. The mean chance is unchanged.
			s.presence = std::clamp((std::lerp(0.5f, 0.9f, a_storminess) + 0.05f - Rand01(s.n, 1)) / 0.1f, 0.0f, 1.0f);
			// Storm gusts last longer (up to about 3/4 of a slot, against 0.3-0.6 in calm weather), so a storm is mostly gusts.
			s.duration = static_cast<float>(slotLength) * std::lerp(std::lerp(0.3f, 0.4f, a_storminess), std::lerp(0.6f, 0.75f, a_storminess), Rand01(s.n, 2));
			s.start = (static_cast<float>(slotLength) - s.duration) * Rand01(s.n, 3);
			return s;
		}

		// A pure function of time, so repeated calls in one frame agree. Storminess makes gusts more likely and stronger.
		float GustAt(double a_seconds, float a_storminess)
		{
			const GustSlot s = GetGustSlot(std::floor(a_seconds / GustSlotLength()), a_storminess);
			if (s.presence <= 0.0f)
				return 0.0f;
			const float x = (static_cast<float>(a_seconds - s.slotStart) - s.start) / s.duration;
			if (x < 0.0f || x > 1.0f)
				return 0.0f;
			const float envelope = x < 0.2f ? SmoothStep(0.0f, 0.2f, x) : (x > 0.5f ? 1.0f - SmoothStep(0.5f, 1.0f, x) : 1.0f);
			return envelope * s.presence * GetGustPeak(a_storminess) * std::lerp(0.7f, 1.0f, Rand01(s.n, 4));
		}

		struct Shift
		{
			float angle = 0.0f;       // radians from the base direction
			float speedScale = 1.0f;  // multiplier on the base speed
			float turn = 0.0f;        // 0-1 envelope of the gust turn
		};

		// Gust turns: some gusts turn the wind. One to three turns per gust, each with its own angle, speed-up and edges,
		// a mix of snaps and ramps. Also pure functions of time. Every earlier slot whose turns can still be running is
		// checked, and overlapping turns are blended, so the angle never steps.
		void AddGustTurns(double a_seconds, float a_storminess, float a_chance, Shift& a_shift)
		{
			const double slotLength = GustSlotLength();
			const double nowSlot = std::floor(a_seconds / slotLength);
			// The longest chain: three turns of 4 s attack, 1.5 s hold, 4 s release and a 1 s gap.
			constexpr double kLongestChain = 31.5;
			const double firstSlot = nowSlot - std::ceil(kLongestChain / slotLength) - 1.0;
			float envSum = 0.0f, angleSum = 0.0f, scaleSum = 0.0f;
			for (double slot = firstSlot; slot <= nowSlot; slot += 1.0) {
				const GustSlot s = GetGustSlot(slot, a_storminess);
				// Soft edges, so turns fade in and out as the weather moves the chance, like the gusts do.
				const float weight = s.presence * std::clamp((a_chance + 0.05f - Rand01(s.n, 20)) / 0.1f, 0.0f, 1.0f) * std::min(a_chance * 20.0f, 1.0f);
				if (weight <= 0.0f)
					continue;
				const int count = Rand01(s.n, 21) < 0.35f ? (Rand01(s.n, 22) < 0.4f ? 3 : 2) : 1;
				float eventStart = s.start + 0.1f * s.duration;  // a little after the gust starts, so the grass is already leaning
				for (int j = 0; j < count; ++j) {
					const uint32_t salt = 30 + static_cast<uint32_t>(j) * 8;
					const float attack = Rand01(s.n, salt) < shiftTuning.snapMix ? std::lerp(0.3f, 0.6f, Rand01(s.n, salt + 1)) : std::lerp(1.5f, 4.0f, Rand01(s.n, salt + 1));
					const float release = Rand01(s.n, salt + 2) < shiftTuning.snapMix ? std::lerp(0.5f, 1.0f, Rand01(s.n, salt + 3)) : std::lerp(1.5f, 4.0f, Rand01(s.n, salt + 3));
					const float hold = count > 1 ? std::lerp(0.5f, 1.5f, Rand01(s.n, salt + 4)) : std::lerp(1.0f, 4.0f, Rand01(s.n, salt + 4));
					const float env = weight * Envelope(static_cast<float>(a_seconds - s.slotStart) - eventStart, attack, hold, release);
					const float sign = Rand01(s.n, salt + 5) < 0.5f ? -1.0f : 1.0f;
					envSum += env;
					angleSum += env * sign * std::lerp(0.45f, 1.0f, Rand01(s.n, salt + 6)) * shiftTuning.maxAngle * kDegToRad;
					scaleSum += env * (std::lerp(1.2f, 2.0f, Rand01(s.n, salt + 7)) - 1.0f);
					eventStart += attack + hold + release + std::lerp(0.2f, 1.0f, Rand01(s.n, salt + 5) * 0.999f);
				}
			}
			const float norm = std::max(envSum, 1.0f);
			a_shift.angle += angleSum / norm;
			a_shift.speedScale *= 1.0f + scaleSum / norm;
			a_shift.turn = std::min(envSum, 1.0f);
		}

		// Lulls: the wind briefly drops, so snow falls more steeply, then picks up again.
		float LullScale(double a_seconds, float a_chance)
		{
			constexpr double kSlot = 11.0;
			const double nowSlot = std::floor(a_seconds / kSlot);
			float scale = 1.0f;
			for (double slot = nowSlot - 1.0; slot <= nowSlot; slot += 1.0) {
				const auto n = static_cast<uint32_t>(static_cast<int64_t>(slot)) ^ 0x5bd1e995U;
				if (Rand01(n, 50) >= a_chance)
					continue;
				const float attack = std::lerp(0.5f, 1.5f, Rand01(n, 51));
				const float hold = std::lerp(0.5f, 2.0f, Rand01(n, 52));
				const float release = std::lerp(1.0f, 2.5f, Rand01(n, 53));
				const float start = static_cast<float>(kSlot) * 0.7f * Rand01(n, 54);
				const float env = Envelope(static_cast<float>(a_seconds - slot * kSlot) - start, attack, hold, release);
				scale = std::min(scale, 1.0f - std::lerp(0.6f, 0.95f, Rand01(n, 55)) * env);
			}
			return scale;
		}

		Shift ShiftAt(double a_seconds, float a_storminess, float a_rain, float a_snow, float a_baseSpeed)
		{
			Shift shift;
			if (!shiftTuning.enabled)
				return shift;
			// Rainy weather always counts; snow counts only when windy, so light snowfall stays calm.
			const float snowStorm = a_snow * SmoothStep(0.3f, 0.6f, a_baseSpeed);
			const float weight = std::clamp(0.5f * a_rain + snowStorm, 0.0f, 1.0f);
			if (weight <= 0.0f)
				return shift;

			// Turbulence: a constant wander from slow sines with unrelated frequencies.
			const float t = static_cast<float>(std::fmod(a_seconds, 100000.0));
			const float wander = 0.55f * std::sin(0.47f * t + 1.1f) + 0.3f * std::sin(1.13f * t + 2.3f) + 0.15f * std::sin(2.71f * t + 0.4f);
			const float surge = 0.6f * std::sin(0.61f * t + 0.7f) + 0.4f * std::sin(1.7f * t + 1.9f);
			const float turbulence = std::clamp(shiftTuning.turbulence, 0.0f, 2.0f) * weight;
			shift.angle = turbulence * 20.0f * kDegToRad * wander;
			shift.speedScale = 1.0f + 0.2f * turbulence * surge;

			const float turnChance = std::clamp(shiftTuning.turnChance, 0.0f, 2.0f) * (0.25f * a_rain + 0.5f * snowStorm);
			AddGustTurns(a_seconds, a_storminess, turnChance, shift);

			shift.speedScale *= LullScale(a_seconds, std::clamp(shiftTuning.lulls, 0.0f, 2.0f) * 0.25f * weight);
			shift.angle = std::clamp(shift.angle, -kMaxAngleOffset, kMaxAngleOffset);
			shift.speedScale = std::clamp(shift.speedScale, 0.0f, 3.0f);
			return shift;
		}
	}

	void Capture(Snapshot::Builder& a_builder)
	{
		DCLF_ZONE("CS.Wind.Capture");
		Block block{};
		if (const auto* sky = CS_ENGINE_READ(Sky, CapturePoint, globals::game::sky)) {
			const auto weather = [](const RE::TESWeather* a_weather) {
				Block::Weather data{};
				if (!a_weather)
					return data;
				using Flag = RE::TESWeather::WeatherDataFlag;
				data.present = true;
				data.rainy = a_weather->data.flags.any(Flag::kRainy);
				data.snow = a_weather->data.flags.any(Flag::kSnow);
				data.cloudy = a_weather->data.flags.any(Flag::kCloudy);
				data.windSpeed = a_weather->data.windSpeed;
				return data;
			};
			block.windSpeed = std::isfinite(sky->windSpeed) ? std::clamp(sky->windSpeed, 0.0f, 1.0f) : 0.0f;
			block.windAngle = std::isfinite(sky->windAngle) ? sky->windAngle : 0.0f;
			block.weatherPct = std::clamp(sky->currentWeatherPct, 0.0f, 1.0f);
			block.current = weather(sky->currentWeather);
			block.last = weather(sky->lastWeather);
		}
		a_builder.Set(block);
	}

	float GetStorminess(const Block::Weather& a_weather)
	{
		if (!a_weather.present)
			return 0.0f;

		// Vanilla weather wind barely differs between clear and storm, so the weather type counts too
		float typeStorminess = 0.0f;
		if (a_weather.rainy)
			typeStorminess = tuning.rainy;
		else if (a_weather.snow)
			typeStorminess = tuning.snow;
		else if (a_weather.cloudy)
			typeStorminess = tuning.cloudy;

		const float wind = static_cast<float>(a_weather.windSpeed) / 255.0f;
		const float windStorminess = std::clamp((wind - tuning.windCalm) / std::max(tuning.windStorm - tuning.windCalm, 0.01f), 0.0f, 1.0f);
		return std::clamp(std::max(typeStorminess, windStorminess), 0.0f, 1.0f);
	}

	void SetStormTuning(const StormTuning& a_tuning)
	{
		SetTuning(tuning, a_tuning);
	}

	void SetGustTuning(const GustTuning& a_tuning)
	{
		SetTuning(gustTuning, a_tuning);
	}

	void SetShiftTuning(const ShiftTuning& a_tuning)
	{
		SetTuning(shiftTuning, a_tuning);
	}

	float GetGustPeak(float a_storminess)
	{
		return std::lerp(0.5f, 1.0f, std::clamp(a_storminess, 0.0f, 1.0f));
	}

	float GetGustAtOffset(float a_offsetSeconds)
	{
		return GustAt(lastSeconds + static_cast<double>(a_offsetSeconds), current.storminess);
	}

	void SetCameraGustDelay(float a_seconds)
	{
		cameraGustDelay = std::isfinite(a_seconds) ? a_seconds : 0.0f;
	}

	float GetCameraGust()
	{
		return GetGustAtOffset(-cameraGustDelay);
	}

	void Update()
	{
		DCLF_ZONE("CS.Wind.Update");
		const auto& snapshot = Snapshot::Current();
		const std::uint64_t id = snapshot ? snapshot->id : 0;
		// The pause-aware clock: gusts and shifts stop while the game is paused (menus, console, loading). With motion interpolation it
		// moves on every render, also between two game updates, and grass draws its base wave on the same time. So a render that repeats
		// a snapshot still updates, or the gusts and flutter would hold and then jump while the wave moves on.
		const double seconds = snapshot ? Snapshot::PresentationClock::GameTime(*snapshot) : 0.0;
		if (id == updatedSnapshot && seconds == lastSeconds && !tuningChanged)
			return;
		updatedSnapshot = id;
		tuningChanged = false;

		Ambient next{};
		if (const auto* sky = Snapshot::CurrentBlock<Block>()) {
			next.baseAngle = sky->windAngle;
			next.baseDirection = float2{ std::cos(sky->windAngle), std::sin(sky->windAngle) };
			next.baseSpeed = sky->windSpeed;
			const auto blend = [&](float a_current, float a_last) {
				return sky->last.present ? a_current * sky->weatherPct + a_last * (1.0f - sky->weatherPct) : a_current;
			};
			next.rain = blend(sky->current.rainy ? 1.0f : 0.0f, sky->last.rainy ? 1.0f : 0.0f);
			next.snow = blend(sky->current.snow ? 1.0f : 0.0f, sky->last.snow ? 1.0f : 0.0f);
			next.storminess = blend(GetStorminess(sky->current), GetStorminess(sky->last));
		}
		lastSeconds = seconds;

		next.gust = GustAt(seconds, next.storminess);

		const Shift shift = ShiftAt(seconds, next.storminess, next.rain, next.snow, next.baseSpeed);
		next.rawAngleOffset = shift.angle;
		next.rawSpeedScale = shift.speedScale;
		next.turn = shift.turn;
		const float rawAngle = next.baseAngle + shift.angle;
		next.rawDirection = float2{ std::cos(rawAngle), std::sin(rawAngle) };

		// Grass and trees follow the shift smoothed, so they lean after the snow instead of popping. The step is the
		// pause-aware time since the last update (0 for a second call in the same frame).
		const double step = seconds - smoothSeconds;
		if (smoothSeconds < 0.0 || step < 0.0 || step > 1.0) {
			smoothAngleOffset = shift.angle;
			smoothSpeedScale = shift.speedScale;
		} else if (step > 0.0) {
			const float k = 1.0f - std::exp(-static_cast<float>(step) / std::clamp(shiftTuning.smoothing, 0.2f, 4.0f));
			smoothAngleOffset += (shift.angle - smoothAngleOffset) * k;
			smoothSpeedScale += (shift.speedScale - smoothSpeedScale) * k;
		}
		smoothSeconds = seconds;

		// Turn the weather's wind the shortest way round, by the pause-aware time since the last update. Done after the raw
		// direction above, which stays on the engine's angle for snow and rain.
		const double turnStep = seconds - angleSeconds;
		if (angleSeconds < 0.0 || turnStep < 0.0 || turnStep > 1.0)
			smoothAngle = next.baseAngle;
		else
			smoothAngle += std::remainder(next.baseAngle - smoothAngle, 6.2831853f) * (1.0f - std::exp(-static_cast<float>(turnStep) / kTurnSeconds));
		angleSeconds = seconds;
		next.baseAngle = smoothAngle;
		next.baseDirection = float2{ std::cos(smoothAngle), std::sin(smoothAngle) };
		next.angle = next.baseAngle + smoothAngleOffset;
		next.direction = float2{ std::cos(next.angle), std::sin(next.angle) };
		next.speed = std::clamp(next.baseSpeed * smoothSpeedScale, 0.0f, 1.0f);
		current = next;
	}

	double GetSeconds()
	{
		return lastSeconds;
	}

	const Ambient& Get()
	{
		return current;
	}
}
