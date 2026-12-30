#include "RainModel.h"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace RainModel
{
	namespace
	{
		/** @brief Max storm wind swing from the weather's direction, radians (50 degrees). */
		constexpr float kStormVeer = 0.87f;
		/** @brief Sideways push in m/s from a full-strength gust at a fresh sheet's middle: ~20 degree lean on heavy drops. */
		constexpr float kGustPushSpeed = 4.0f;
		/** @brief Seconds for drops to pick up or lose a gust's push, so they ease in rather than snapping at the sheet's edge. */
		constexpr float kGustPushResponse = 1.5f;
		/**
		 * @brief Share of the wind speed the rain drifts at; wind near the ground is slower than the weather's. Drops get
		 * pushed by whatever the engine's own drift lacks.
		 */
		constexpr float kWindDriftShare = 0.6f;
		/** @brief Seconds over which the camera velocity is eased. */
		constexpr float kCameraVelocityResponse = 1.0f;
		/** @brief m/s: a faster camera step is a teleport. */
		constexpr float kMaxCameraSpeed = 50.0f;
		constexpr float kLightFadeTime = 0.3f;     ///< Real s a light takes to fade into or out of the list
		constexpr float kLightHysteresis = 1.25f;  ///< How many times a held light's rank another must beat to take its place
	}

	float StormSwing(float a_time)
	{
		return 0.6f * std::sin(a_time * 0.27f) + 0.4f * std::sin(a_time * 0.63f + 1.3f);
	}

	Wind MakeWind(float a_angle, float a_speed, float a_gustiness, float a_gustTime)
	{
		const float veer = kStormVeer * std::min(a_gustiness, 1.0f);
		const float angle = a_angle + veer * StormSwing(a_gustTime);
		const float speed = std::isfinite(a_speed) ? std::max(a_speed, 0.0f) : 0.0f;
		if (!std::isfinite(angle) || !std::isfinite(a_angle))
			return { .speed = speed };
		return { .direction = { std::cos(angle), std::sin(angle) }, .speed = speed, .mean = { std::cos(a_angle), std::sin(a_angle) }, .veer = veer };
	}

	namespace
	{
		// CPU copy of Raindrop.hlsli's gust field, read at the camera. Mirrors its Gust* constants, GustRandom, GustNoise and
		// GustSheets
		namespace GustField
		{
			constexpr float kCell = 300.0f;
			constexpr float kChance = 0.65f;
			constexpr float kLifetime = 60.0f;
			constexpr float kMinLength = 120.0f;
			constexpr float kMaxLength = 280.0f;
			constexpr float kThickness = 25.0f;
			constexpr float kSpread = 2.0f;
			constexpr float kBow = 0.08f;
			constexpr float kTipDepth = 0.3f;
			constexpr float kWake = 0.15f;
			constexpr float kWakeOffset = 2.0f;
			constexpr float kWakeLength = 3.0f;
			constexpr float kGathering = 3.5f;
			constexpr float kBendScale = 600.0f;
			constexpr float kBend = 80.0f;

			/** @brief Random::pcg3d. */
			std::array<std::uint32_t, 3> Pcg3d(std::uint32_t a_x, std::uint32_t a_y, std::uint32_t a_z)
			{
				std::uint32_t x = a_x * 1664525u + 1013904223u, y = a_y * 1664525u + 1013904223u, z = a_z * 1664525u + 1013904223u;
				x += y * z;
				y += z * x;
				z += x * y;
				x ^= x >> 16u;
				y ^= y >> 16u;
				z ^= z >> 16u;
				x += y * z;
				y += z * x;
				z += x * y;
				return { x, y, z };
			}

			std::array<float, 3> Random(std::uint32_t a_x, std::uint32_t a_y, std::uint32_t a_z)
			{
				const auto h = Pcg3d(a_x, a_y, a_z);
				return { (h[0] >> 8) / 16777216.0f, (h[1] >> 8) / 16777216.0f, (h[2] >> 8) / 16777216.0f };
			}

			/** @brief Two independent smooth noises in [-1, 1] from one hash per corner. Mirrors Raindrop::GustNoise2. */
			std::array<float, 2> Noise2(float a_x, float a_y, float a_z, std::uint32_t a_seed)
			{
				const float lx = std::floor(a_x), ly = std::floor(a_y), lz = std::floor(a_z);
				const auto fade = [](float f) { return f * f * (3.0f - 2.0f * f); };
				const float ux = fade(a_x - lx), uy = fade(a_y - ly), uz = fade(a_z - lz);
				std::array<float, 8> cornersX{}, cornersY{};
				for (std::uint32_t k = 0; k < 8; ++k) {
					const auto cx = static_cast<std::uint32_t>(static_cast<int>(lx) + static_cast<int>(k & 1));
					const auto cy = static_cast<std::uint32_t>(static_cast<int>(ly) + static_cast<int>((k >> 1) & 1));
					const auto cz = static_cast<std::uint32_t>(static_cast<int>(lz) + static_cast<int>((k >> 2) & 1));
					const auto h = Pcg3d(cx ^ a_seed, cy ^ a_seed, cz ^ a_seed);
					cornersX[k] = (h[0] >> 8) / 8388608.0f - 1.0f;
					cornersY[k] = (h[1] >> 8) / 8388608.0f - 1.0f;
				}
				const auto mix = [](float a, float b, float t) { return a + (b - a) * t; };
				const auto trilinear = [&](const std::array<float, 8>& c) {
					return mix(mix(mix(c[0], c[1], ux), mix(c[2], c[3], ux), uy), mix(mix(c[4], c[5], ux), mix(c[6], c[7], ux), uy), uz);
				};
				return { trilinear(cornersX), trilinear(cornersY) };
			}

			/** @brief Rain gathered by the sheets and removed by their wakes. Mirrors Raindrop::GustSheets. */
			std::array<float, 2> Sheets(float a_airX, float a_airY, const Wind& a_wind, float a_time)
			{
				const int homeX = static_cast<int>(std::floor(a_airX / kCell)), homeY = static_cast<int>(std::floor(a_airY / kCell));
				std::array<float, 2> sheets{};
				for (int y = -1; y <= 1; ++y) {
					for (int x = -1; x <= 1; ++x) {
						const int squareX = homeX + x, squareY = homeY + y;
						const auto seedX = static_cast<std::uint32_t>(squareX), seedY = static_cast<std::uint32_t>(squareY);
						const float phase = Random(seedX, seedY, 0x51ED27u)[0];
						const float cycle = a_time / kLifetime + phase;
						const float life = cycle - std::floor(cycle);
						const auto cycleSeed = static_cast<std::uint32_t>(static_cast<int>(std::floor(cycle)));
						const auto draw = Random(seedX, seedY, cycleSeed);
						if (draw[2] >= kChance)
							continue;
						const auto shape = Random(seedX, seedY, cycleSeed ^ 0x68E31DA4u);
						const float turn = a_wind.veer * StormSwing((std::floor(cycle) - phase) * kLifetime);
						const float alongX = a_wind.mean.x * std::cos(turn) - a_wind.mean.y * std::sin(turn);
						const float alongY = a_wind.mean.x * std::sin(turn) + a_wind.mean.y * std::cos(turn);
						const float acrossX = -alongY, acrossY = alongX;
						const float offsetX = a_airX - (static_cast<float>(squareX) + draw[0]) * kCell;
						const float offsetY = a_airY - (static_cast<float>(squareY) + draw[1]) * kCell;
						const float halfLength = kMinLength + (kMaxLength - kMinLength) * shape[0];
						const float side = (offsetX * acrossX + offsetY * acrossY) / halfLength;
						if (std::abs(side) >= 1.0f)
							continue;
						const float arc = std::clamp(1.0f - side * side, 0.0f, 1.0f);
						const float depth = offsetX * alongX + offsetY * alongY - kBow * halfLength * arc;
						const float sheetDepth = kThickness * (1.0f + kSpread * life) * (kTipDepth + (1.0f - kTipDepth) * arc);
						const float thickness = sheetDepth * (depth > 0.0f ? 0.6f : 1.6f);
						// Sheet and wake fade out before the edge of the 3x3 search
						const float reach = std::clamp((std::abs(depth) / kCell - 0.6f) / 0.4f, 0.0f, 1.0f);
						const float searchFade = 1.0f - reach * reach * (3.0f - 2.0f * reach);
						const float profile = std::exp(-depth * depth / (thickness * thickness)) * searchFade;
						const float wakeDistance = (depth + kWakeOffset * sheetDepth) / (kWakeLength * sheetDepth);
						const float wake = std::exp(-wakeDistance * wakeDistance) * searchFade;
						const float t = std::clamp((std::abs(side) - 0.5f) / 0.5f, 0.0f, 1.0f);
						const float ends = 1.0f - t * t * (3.0f - 2.0f * t);
						const float rise = std::clamp(life / 0.12f, 0.0f, 1.0f);
						const float fall = std::clamp((life - 0.3f) / 0.7f, 0.0f, 1.0f);
						const float envelope = rise * rise * (3.0f - 2.0f * rise) * (1.0f - fall * fall * (3.0f - 2.0f * fall)) / (1.0f + kSpread * life);
						const float weight = (0.5f + 0.5f * shape[1]) * envelope * ends;
						sheets[0] += weight * profile;
						sheets[1] += weight * wake;
					}
				}
				return sheets;
			}
		}
	}

	void Gusts::Update(const Wind& a_wind, const Input& a_input)
	{
		const float seconds = a_input.seconds;
		if (!std::isfinite(seconds) || seconds <= 0.0f)
			return;
		// Integrate the wind velocity, so existing sheets keep drifting with the air when the wind turns instead of swinging
		// about the world origin. Reset now and then to keep precision; that only moves where gusts form
		drift[0] += a_wind.direction.x * a_wind.speed * seconds;
		drift[1] += a_wind.direction.y * a_wind.speed * seconds;
		time += seconds;
		if (std::abs(drift[0]) > 1e5 || std::abs(drift[1]) > 1e5 || time > 1e5) {
			drift[0] = drift[1] = 0.0;
			time = 0.0;
		}

		// The sheet over the camera, read as the shaders read it
		float airX = a_input.eye.x - static_cast<float>(drift[0]);
		float airY = a_input.eye.y - static_cast<float>(drift[1]);
		const float now = static_cast<float>(time);
		const float bendZ = now / GustField::kLifetime * 0.5f;
		const auto [bendX, bendY] = GustField::Noise2(airX / GustField::kBendScale, airY / GustField::kBendScale, bendZ, 0x2C9277B5u);
		airX += GustField::kBend * bendX;
		airY += GustField::kBend * bendY;
		const auto [sheets, wake] = a_input.gustiness > 0.0f ? GustField::Sheets(airX, airY, a_wind, now) : std::array<float, 2>{};
		atCamera = std::max(1.0f + a_input.gustiness * (sheets * GustField::kGathering - wake * GustField::kWake), 0.0f);
		if (!std::isfinite(atCamera))
			atCamera = 1.0f;

		// Push = what the engine's drift lacks of kWindDriftShare of the wind, plus the gust over the camera, both scaled by
		// Wind Sensitivity. Wraps over the rain volume, which the shaders' wrap hides
		const float steadyDrift = std::max(a_input.windSensitivity * kWindDriftShare * a_wind.speed - a_input.engineDrift, 0.0f);
		if (std::isfinite(sheets))
			pushedSheets += (std::min(sheets, 1.0f) - pushedSheets) * (1.0f - std::exp(-seconds / kGustPushResponse));
		const float sheetDrift = a_input.windSensitivity * kGustPushSpeed * a_input.gustiness * pushedSheets;
		const float speed = std::isfinite(steadyDrift + sheetDrift) ? steadyDrift + sheetDrift : 0.0f;
		pushVelocity = { a_wind.direction.x * speed, a_wind.direction.y * speed };
		if (a_input.volumeSize > 0.0f) {
			push[0] = std::fmod(push[0] + pushVelocity.x * seconds, static_cast<double>(a_input.volumeSize));
			push[1] = std::fmod(push[1] + pushVelocity.y * seconds, static_cast<double>(a_input.volumeSize));
		}
	}

	namespace
	{
		// Mirrors Raindrop.hlsli's size distribution, diameters in mm
		constexpr float kSteadySlope = 4.1f, kStormSlope = 3.0f, kSteadyIntercept = 8000.0f;
		constexpr float kMinimumDiameter = 0.5f, kMaximumDiameter = 5.0f, kReferenceDiameter = 0.92f;

		/** @brief Mirrors Raindrop::TerminalVelocity. */
		float TerminalVelocity(float a_diameter)
		{
			return 9.65f - 10.3f * std::exp(-0.6f * a_diameter);
		}

		/** @brief Drops per m^3 in the drawn diameters at a rain rate in mm/h, over N0. Mirrors Raindrop::NumberDensity. */
		float VisibleDropDensity(float a_rainRate)
		{
			const float rate = kSteadySlope * std::pow(a_rainRate, -0.21f);
			return (std::exp(-kMinimumDiameter * rate) - std::exp(-kMaximumDiameter * rate)) / rate;
		}
	}

	float ReferenceFallSpeed()
	{
		static const float speed = TerminalVelocity(kReferenceDiameter);
		return speed;
	}

	double AdvanceFall(double a_fall, float a_seconds, float a_volumeSize)
	{
		const float fall = -ReferenceFallSpeed() * a_seconds;
		if (!std::isfinite(fall) || a_volumeSize <= 0.0f)
			return a_fall;
		return std::fmod(a_fall + fall, static_cast<double>(kFallSpeedSteps) * a_volumeSize);
	}

	float VolumeCopies(float a_dropDensity, float a_rainRate)
	{
		static const float referenceDensity = VisibleDropDensity(kReferenceRainRate);
		return a_dropDensity * VisibleDropDensity(a_rainRate) / referenceDensity;
	}

	SizeClasses GetSizeClasses(float a_rainRate, float a_storminess)
	{
		constexpr std::array<float, 4> kClassEdges{ 0.5f, 1.0f, 2.0f, 5.0f };  // Mirrors RainLayers::ClassEdges
		const float rainRate = std::max(a_rainRate, 0.1f);
		const float steady = kSteadySlope * std::pow(rainRate, -0.21f);
		const float l = std::lerp(kSteadySlope, kStormSlope, std::clamp(a_storminess, 0.0f, 1.0f)) * std::pow(rainRate, -0.21f);
		const float count = kSteadyIntercept / steady * (std::exp(-steady * kMinimumDiameter) - std::exp(-steady * kMaximumDiameter));
		const float intercept = count * l / std::max(std::exp(-l * kMinimumDiameter) - std::exp(-l * kMaximumDiameter), 1e-6f);
		// Integral of D^2 exp(-l D) from a_diameter up, without its constant factor
		const auto areaAbove = [l](float a_diameter) { return std::exp(-l * a_diameter) * (a_diameter * a_diameter / l + 2.0f * a_diameter / (l * l) + 2.0f / (l * l * l)); };
		SizeClasses result{ .slope = l };
		for (std::size_t k = 0; k < result.classes.size(); ++k) {
			const float minimum = kClassEdges[k], maximum = kClassEdges[k + 1];
			const float range = maximum - minimum;
			const float tail = std::exp(-l * range);
			const float meanDiameter = minimum + 1.0f / l - range * tail / (1.0f - tail);
			// Shaders round half to even
			const float speedScale = std::max(1.0f, std::nearbyint(TerminalVelocity(meanDiameter) / TerminalVelocity(kReferenceDiameter) * kFallSpeedSteps)) / kFallSpeedSteps;
			const float crossSection = intercept * 0.25f * std::numbers::pi_v<float> * (areaAbove(minimum) - areaAbove(maximum)) * 1e-6f;
			const float numberDensity = intercept / l * (std::exp(-l * minimum) - std::exp(-l * maximum));
			result.classes[k] = { speedScale, crossSection, numberDensity, 1.0f - tail };
			result.crossSection += crossSection;
		}
		return result;
	}

	bool CameraMotion::Update(DirectX::XMFLOAT2 a_position, float a_realSeconds)
	{
		step = {};
		bool teleported = false;
		if (measured && a_realSeconds > 0.0f) {
			const DirectX::XMFLOAT2 rate{ (a_position.x - last.x) / a_realSeconds, (a_position.y - last.y) / a_realSeconds };
			const float speed = std::sqrt(rate.x * rate.x + rate.y * rate.y);
			teleported = !std::isfinite(speed) || speed > kMaxCameraSpeed;
			if (teleported) {
				velocity = {};
			} else {
				const float blend = 1.0f - std::exp(-a_realSeconds / kCameraVelocityResponse);
				velocity = { std::lerp(velocity.x, rate.x, blend), std::lerp(velocity.y, rate.y, blend) };
				step = { a_position.x - last.x, a_position.y - last.y };
			}
		}
		last = a_position;
		measured = std::isfinite(a_position.x) && std::isfinite(a_position.y);
		return !teleported;
	}

	void MotionHistory::Advance(DirectX::XMFLOAT2 a_travel, float a_realSeconds)
	{
		const double frameStart[2]{ travel[0], travel[1] };
		if (std::isfinite(a_travel.x) && std::isfinite(a_travel.y)) {
			travel[0] += a_travel.x;
			travel[1] += a_travel.y;
		}
		if (reset) {
			count = 0;
			age = 0.0f;
			reset = false;
		}
		age += a_realSeconds;
		constexpr float period = 1.0f / kRate;
		for (std::uint32_t pushed = 0; age >= period && pushed < kSize; ++pushed) {
			age -= period;
			head = (head + 1) % kSize;
			// A long frame holds several samples: each takes the travel at its own time, age before the frame's end, with the
			// travel taken as steady over the frame
			const double through = std::clamp(1.0 - static_cast<double>(age) / a_realSeconds, 0.0, 1.0);
			samples[head] = { std::lerp(frameStart[0], travel[0], through), std::lerp(frameStart[1], travel[1], through) };
			count = std::min(count + 1, kSize);
		}
		age = std::min(age, period);

		since[0] = {};
		DirectX::XMFLOAT2 oldest{};
		for (std::uint32_t k = 1; k <= kSize; ++k) {
			if (k <= count) {
				const auto& sample = samples[(head + kSize - (k - 1)) % kSize];
				oldest = { static_cast<float>(travel[0] - sample[0]), static_cast<float>(travel[1] - sample[1]) };
			}
			since[k] = oldest;
		}
	}

	void MotionHistory::FillDriftTable(DirectX::XMFLOAT2 a_velocity, std::span<DirectX::XMFLOAT4, kTableSize> a_table) const
	{
		const float newest = std::max(age, 1e-4f);  // Real s from now to the newest sample
		// The drops' travel since tau real s ago, linear between the history samples
		const auto driftSince = [&](float a_tau) -> DirectX::XMFLOAT2 {
			if (a_tau <= 0.0f)
				return { a_velocity.x * a_tau, a_velocity.y * a_tau };
			const float index = a_tau < newest ? a_tau / newest : 1.0f + (a_tau - newest) * kRate;
			if (index >= static_cast<float>(count))
				return since[count];
			const auto i = static_cast<std::uint32_t>(index);
			const float share = index - static_cast<float>(i);
			return { std::lerp(since[i].x, since[i + 1].x, share), std::lerp(since[i].y, since[i + 1].y, share) };
		};
		// The table times hold every bend of the travel and of its averaged rate past the newest sample, so the shader's
		// linear lookup between them returns both exactly; before it, the shader takes the travel itself (DriftAt)
		constexpr float step = 0.5f / kRate;
		for (std::uint32_t j = 0; j < kTableSize; ++j) {
			const float tau = j == 0 ? -kSlopeWindow : newest - kSlopeWindow + static_cast<float>(j - 1) * step;
			const auto path = driftSince(tau);
			const auto after = driftSince(tau + kSlopeWindow);
			const auto before = driftSince(tau - kSlopeWindow);
			a_table[j] = { path.x, path.y, (after.x - before.x) / (2.0f * kSlopeWindow), (after.y - before.y) / (2.0f * kSlopeWindow) };
		}
	}

	void LightList::Update(std::vector<Candidate>& a_candidates, float a_realSeconds)
	{
		// Lights in the list rank higher, so they keep their place against near-equal ones
		for (auto& candidate : a_candidates) {
			for (std::uint32_t i = 0; i < count; ++i) {
				if (slots[i].key == candidate.key) {
					candidate.slot = i;
					candidate.rank *= kLightHysteresis;
					break;
				}
			}
		}
		const std::size_t wanted = std::min<std::size_t>(a_candidates.size(), kMaxLights);
		std::partial_sort(a_candidates.begin(), a_candidates.begin() + wanted, a_candidates.end(),
			[](const Candidate& a_left, const Candidate& a_right) { return a_left.rank > a_right.rank; });

		// Lights in the list follow the light while it's still lit, and fade in while wanted, out otherwise. One that
		// disappears fades out where it was last seen
		std::array<bool, kMaxLights> keep{};
		for (std::size_t i = 0; i < a_candidates.size(); ++i) {
			const auto& candidate = a_candidates[i];
			if (candidate.slot == kMaxLights)
				continue;
			slots[candidate.slot].position = candidate.position;
			slots[candidate.slot].color = candidate.color;
			keep[candidate.slot] = keep[candidate.slot] || i < wanted;
		}
		const float step = std::isfinite(a_realSeconds) && a_realSeconds > 0.0f ? a_realSeconds / kLightFadeTime : 0.0f;
		std::uint32_t held = 0;
		for (std::uint32_t i = 0; i < count; ++i) {
			Slot slot = slots[i];
			slot.weight = keep[i] ? std::min(slot.weight + step, 1.0f) : std::max(slot.weight - step, 0.0f);
			// A light that has faded out frees its slot
			if (keep[i] || slot.weight > 0.0f)
				slots[held++] = slot;
		}
		count = held;
		// Wanted lights not in the list take the free slots, fading in from zero; with none free they wait for one
		for (std::size_t i = 0; i < wanted && count < kMaxLights; ++i) {
			const auto& candidate = a_candidates[i];
			if (candidate.slot == kMaxLights)
				slots[count++] = { candidate.key, std::min(step, 1.0f), candidate.position, candidate.color };
		}
	}

	std::uint32_t LightList::Write(std::span<DirectX::XMFLOAT4, kMaxLights> a_positions, std::span<DirectX::XMFLOAT4, kMaxLights> a_colors) const
	{
		std::uint32_t written = 0;
		for (std::uint32_t i = 0; i < count; ++i) {
			const auto& slot = slots[i];
			const float weight = slot.weight * slot.weight * (3.0f - 2.0f * slot.weight);
			if (weight <= 0.0f)
				continue;
			a_positions[written] = slot.position;
			a_colors[written] = { slot.color.x, slot.color.y, slot.color.z, slot.color.w * weight };
			++written;
		}
		return written;
	}
}
