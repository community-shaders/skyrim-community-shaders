#include "AtmosphericOptics.h"

#include "Globals.h"
#include "I18n/I18n.h"
#include "State.h"

#include <cmath>

#define I18N_KEY_PREFIX "feature.atmospheric_optics."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	AtmosphericOptics::Settings,
	Enabled,
	FollowWeather,
	MoonHalos,
	Brightness,
	HaloDayChance,
	RareDisplayChance)

namespace
{
	using Display = AtmosphericOptics::Display;

	// The everyday displays, then the rare full one last
	constexpr Display kPlates{ 0.3f, 1.0f, 0.0f, 0.35f, 0.0f, 0.9f };  // bright tall sun dogs and a pillar
	constexpr Display kRing{ 1.0f, 0.85f, 0.0f, 0.0f, 0.0f, 0.75f };   // soft ring with sun dogs melting into it
	constexpr Display kThin{ 0.5f, 0.5f, 0.0f, 0.0f, 1.0f, 0.6f };     // thin cloud, soft and grey
	constexpr Display kColumns{ 0.8f, 0.8f, 1.0f, 1.0f, 0.0f, 0.2f };  // tangent arcs and the parhelic band

	Display Lerp(const Display& a, const Display& b, float t)
	{
		return { std::lerp(a.ring, b.ring, t), std::lerp(a.plates, b.plates, t), std::lerp(a.columns, b.columns, t),
			std::lerp(a.parhelic, b.parhelic, t), std::lerp(a.washout, b.washout, t), std::lerp(a.wobble, b.wobble, t) };
	}

	// Adds up the chance of all weathers in a list and of those that bring snow
	void CountSnow(RE::BSSimpleList<RE::WeatherType*>& a_list, float& o_snow, float& o_total)
	{
		for (const auto* entry : a_list) {
			if (!entry || !entry->weather)
				continue;
			const float chance = static_cast<float>(entry->chance);
			o_total += chance;
			if (entry->weather->data.flags.any(RE::TESWeather::WeatherDataFlag::kSnow))
				o_snow += chance;
		}
	}

	// Share of the local weather chances that bring snow: halos are far more common in cold air
	float GetColdness(RE::TESObjectCELL* a_cell)
	{
		float snow = 0.0f;
		float total = 0.0f;
		if (const auto regions = a_cell ? a_cell->GetRegionList(false) : nullptr) {
			for (const auto* region : *regions) {
				if (!region || !region->dataList)
					continue;
				for (auto* data : region->dataList->regionDataList)
					if (data && data->GetType() == RE::TESRegionData::Type::kWeather)
						CountSnow(static_cast<RE::TESRegionDataWeather*>(data)->weatherTypes, snow, total);
			}
		}
		// Places without their own weather list use the climate's
		const auto sky = globals::game::sky;
		if (total <= 0.0f && sky && sky->currentClimate)
			CountSnow(sky->currentClimate->weatherList, snow, total);
		return total > 0.0f ? snow / total : 0.0f;
	}

	// Cloudy weather share of the sky, blended through the transition
	float GetCloudiness()
	{
		const auto sky = globals::game::sky;
		if (!sky)
			return 0.0f;
		auto cloudy = [](const RE::TESWeather* w) {
			return w && w->data.flags.any(RE::TESWeather::WeatherDataFlag::kCloudy) ? 1.0f : 0.0f;
		};
		return std::lerp(cloudy(sky->lastWeather), cloudy(sky->currentWeather), std::clamp(sky->currentWeatherPct, 0.0f, 1.0f));
	}
}

float AtmosphericOptics::GetWeatherStrength(const RE::TESWeather* a_weather, float a_coldness)
{
	if (!a_weather)
		return 0.0f;
	using Flag = RE::TESWeather::WeatherDataFlag;
	const auto& flags = a_weather->data.flags;
	if (flags.any(Flag::kRainy))
		return 0.0f;
	// Clear days in cold regions carry the most ice crystals
	const float clear = std::lerp(0.35f, 1.0f, a_coldness);
	float strength = flags.any(Flag::kSnow) ? 1.0f : (flags.any(Flag::kCloudy) ? 0.4f : clear);
	// Weathers that hide the sun's glare are too thick for its light to reach the crystals
	const float glare = static_cast<float>(a_weather->data.sunGlare) / 255.0f;
	return strength * std::clamp((glare - 0.05f) / 0.35f, 0.0f, 1.0f);
}

float AtmosphericOptics::GetSkyStrength()
{
	const auto sky = globals::game::sky;
	if (!sky || sky->mode.get() != RE::Sky::Mode::kFull)
		return 0.0f;
	// Region weather lists only change with the cell, so the coldness is worked out once per cell
	const auto player = RE::PlayerCharacter::GetSingleton();
	const auto cell = player ? player->GetParentCell() : nullptr;
	if (cell != coldnessCell) {
		coldnessCell = cell;
		coldness = GetColdness(cell);
	}
	const float t = std::clamp(sky->currentWeatherPct, 0.0f, 1.0f);
	return std::lerp(GetWeatherStrength(sky->lastWeather, coldness), GetWeatherStrength(sky->currentWeather, coldness), t);
}

uint32_t AtmosphericOptics::GetDayIndex()
{
	if (!globals::game::calendar)
		return 0;
	return static_cast<uint32_t>(std::max(std::floor(globals::game::calendar->GetDaysPassed()), 0.0f));
}

AtmosphericOptics::Display AtmosphericOptics::GetDay(bool& o_haloDay, bool& o_rare) const
{
	const uint32_t day = GetDayIndex();
	auto roll = [day](uint32_t salt) {
		uint32_t x = day * 747796405u + salt * 2891336453u;
		x ^= x >> 16;
		x *= 0x7feb352du;
		x ^= x >> 15;
		x *= 0x846ca68bu;
		x ^= x >> 16;
		return static_cast<float>(x & 0xFFFFFF) / static_cast<float>(0x1000000);
	};

	o_haloDay = roll(1) < settings.HaloDayChance;
	o_rare = roll(2) < settings.RareDisplayChance;
	Display display = o_rare ? kColumns : Lerp(kRing, kPlates, roll(3));
	// Thin cloud greys the display out, whatever the crystals
	return Lerp(display, kThin, GetCloudiness());
}

AtmosphericOptics::CommonBufferData AtmosphericOptics::GetCommonBufferData()
{
	if (!loaded || !settings.Enabled) {
		strength = 0.0f;
		lastUpdate = {};
		return {};
	}

	bool haloDay = false;
	bool rare = false;
	const Display display = GetDay(haloDay, rare);
	const float weather = settings.FollowWeather ? GetSkyStrength() : 1.0f;
	const float target = (haloDay || !settings.FollowWeather) ? weather * settings.Brightness : 0.0f;

	// Ease toward the target so halos fade in and out instead of popping
	const auto now = std::chrono::steady_clock::now();
	const bool firstFrame = lastUpdate.time_since_epoch().count() == 0;
	const float delta = firstFrame ? 0.0f : std::clamp(std::chrono::duration<float>(now - lastUpdate).count(), 0.0f, 0.1f);
	lastUpdate = now;
	strength = firstFrame || !std::isfinite(strength) ? target : strength + std::clamp(target - strength, -0.2f * delta, 0.2f * delta);
	// Snap off only while fading out; a fade-in starts below the threshold
	if (target < kMinStrength && strength < kMinStrength)
		strength = 0.0f;

	CommonBufferData data{};
	data.Crystals = { display.ring, display.plates, display.columns, display.parhelic };
	data.Look = { display.washout, display.wobble, strength, settings.MoonHalos ? 1.0f : 0.0f };
	data.Time = static_cast<float>(globals::state->timer);
	data.Enabled = strength > 0.0f ? 1u : 0u;
	return data;
}

void AtmosphericOptics::DrawSettings()
{
	ImGui::Checkbox(T(TKEY("enabled"), "Enabled"), &settings.Enabled);
	{
		bool haloDay = false;
		bool rare = false;
		GetDay(haloDay, rare);
		const char* today = !haloDay ? T(TKEY("today_none"), "No halos") : (rare ? T(TKEY("today_rare"), "Rare full display") : T(TKEY("today_halo"), "Halo day"));
		ImGui::SameLine();
		ImGui::TextDisabled("%s %s", T(TKEY("today"), "Today:"), today);
		ImGui::TextDisabled("%s %.1f%%", T(TKEY("showing_now"), "Halos in the sky now:"), strength * 100.0f);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("showing_now_tooltip"), "Follows the weather: strongest on clear days in cold regions, faint in cloud, none in rain or heavy snow."));
		}
	}
	ImGui::Spacing();

	ImGui::SliderFloat(T(TKEY("brightness"), "Brightness"), &settings.Brightness, 0.0f, 2.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	ImGui::SliderFloat(T(TKEY("halo_day_chance"), "Halo Days"), &settings.HaloDayChance, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("halo_day_chance_tooltip"), "How many days show halos when the weather allows it."));
	}
	ImGui::SliderFloat(T(TKEY("rare_display_chance"), "Rare Displays"), &settings.RareDisplayChance, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("rare_display_chance_tooltip"), "How many halo days get the full display with tangent arcs and the white band."));
	}
	ImGui::Checkbox(T(TKEY("follow_weather"), "Follow Weather"), &settings.FollowWeather);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("follow_weather_tooltip"), "Off shows halos every day in any weather."));
	}
	ImGui::Checkbox(T(TKEY("moon_halos"), "Moon Halos"), &settings.MoonHalos);
}

void AtmosphericOptics::LoadSettings(json& o_json)
{
	settings = o_json;

	// Keep hand-edited values inside the slider ranges; a non-finite value falls back to its default
	const Settings defaults{};
	auto sanitize = [](float& value, float fallback, float minValue, float maxValue) {
		value = std::isfinite(value) ? std::clamp(value, minValue, maxValue) : fallback;
	};
	sanitize(settings.Brightness, defaults.Brightness, 0.0f, 2.0f);
	sanitize(settings.HaloDayChance, defaults.HaloDayChance, 0.0f, 1.0f);
	sanitize(settings.RareDisplayChance, defaults.RareDisplayChance, 0.0f, 1.0f);
}

void AtmosphericOptics::SaveSettings(json& o_json)
{
	o_json = settings;
}

void AtmosphericOptics::RestoreDefaultSettings()
{
	settings = {};
}

#undef I18N_KEY_PREFIX
