#include "AtmosphericOptics.h"

#include "Features/PhysicalSky.h"
#include "Globals.h"
#include "I18n/I18n.h"
#include "SkySync.h"
#include "State.h"
#include "Utils/Moon.h"

#include <array>
#include <cmath>

#define I18N_KEY_PREFIX "feature.atmospheric_optics."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	AtmosphericOptics::Settings,
	Enabled,
	FollowWeather,
	SunBrightness,
	MoonBrightness,
	CoronaBrightness,
	PillarBrightness,
	HaloDayChance,
	RareDisplayChance,
	ForcedDisplay)

namespace
{
	using Display = AtmosphericOptics::Display;

	// The everyday displays, then the rare full one last
	constexpr Display kSunDogs{ 0.15f, 1.0f, 0.0f, 0.25f, 0.0f, 0.6f };  // bright sun dogs and a pillar, barely a ring
	constexpr Display kRing{ 1.0f, 0.85f, 0.0f, 0.0f, 0.0f, 0.75f };     // full ring with sun dogs on it
	constexpr Display kHazy{ 0.9f, 0.35f, 0.0f, 0.0f, 0.85f, 0.9f };     // milky veil: wide pale ring, faint soft dogs
	constexpr Display kThin{ 0.5f, 0.5f, 0.0f, 0.0f, 1.0f, 0.6f };       // thin cloud, soft and grey
	constexpr Display kFull{ 0.8f, 0.8f, 1.0f, 1.0f, 0.0f, 0.2f };       // tangent arcs and the parhelic band

	constexpr float kFadeRate = 0.2f;          // how fast the halos ease in and out, per second
	constexpr float kGlareFloor = 0.05f;       // below this much sun glare a weather is too thick for any halo
	constexpr float kNightSunHeight = -0.07f;  // sun about 4° down: the moons take over
	constexpr float kSpellFadeHours = 0.75f;   // how long a passing spell of cirrus takes to fade
	constexpr float kDropletMin = 8.0f;        // cloud droplet sizes in micrometres; smaller ones spread wider rings
	constexpr float kDropletMax = 22.0f;

	// Seen brightness of each phase next to full; the moon dims far faster than it shrinks
	constexpr std::array<float, RE::Moon::Phases::Phase::kTotal> kPhaseLight{ 1.0f, 0.35f, 0.1f, 0.03f, 0.0f, 0.03f, 0.1f, 0.35f };

	Display Lerp(const Display& a, const Display& b, float t)
	{
		return { std::lerp(a.ring, b.ring, t), std::lerp(a.plates, b.plates, t), std::lerp(a.columns, b.columns, t),
			std::lerp(a.parhelic, b.parhelic, t), std::lerp(a.washout, b.washout, t), std::lerp(a.wobble, b.wobble, t) };
	}

	// Repeatable random number from 0 to 1 for a day or night and a salt
	float Roll(uint32_t a_seed, uint32_t a_salt)
	{
		uint32_t x = a_seed * 747796405u + a_salt * 2891336453u;
		x ^= x >> 16;
		x *= 0x7feb352du;
		x ^= x >> 15;
		x *= 0x846ca68bu;
		x ^= x >> 16;
		return static_cast<float>(x & 0xFFFFFF) / static_cast<float>(0x1000000);
	}

	float GetGlare(const RE::TESWeather* a_weather, float a_range)
	{
		const float glare = static_cast<float>(a_weather->data.sunGlare) / 255.0f;
		return std::clamp((glare - kGlareFloor) / a_range, 0.0f, 1.0f);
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

	// Thin cirrostratus runs ahead of rain and snow, so a halo shows while the weather turns
	bool IsFront()
	{
		const auto sky = globals::game::sky;
		using Flag = RE::TESWeather::WeatherDataFlag;
		auto wet = [](const RE::TESWeather* w) { return w && w->data.flags.any(Flag::kRainy, Flag::kSnow); };
		return sky && sky->currentWeatherPct < 1.0f && wet(sky->currentWeather) && !wet(sky->lastWeather);
	}

	bool IsNight()
	{
		const auto sky = globals::game::sky;
		return sky && globals::features::skySync.GetCelestialDirection(sky, SkySync::Caster::Sun).z < kNightSunHeight;
	}

	// Halos come and go as cirrus drifts over: one to three spells of a few hours in each half day
	float GetSpell(uint32_t a_seed, float a_hours, float a_start)
	{
		float spell = 0.0f;
		for (uint32_t i = 0; i < 3; ++i) {
			if (i > 0 && Roll(a_seed, 10 + i) > 0.9f - 0.3f * i)
				continue;
			const float center = a_start + 1.0f + 10.0f * Roll(a_seed, 20 + i);
			const float half = 0.5f + 1.5f * Roll(a_seed, 30 + i);
			const float t = std::clamp((std::abs(a_hours - center) - half) / kSpellFadeHours, 0.0f, 1.0f);
			spell = std::max(spell, 1.0f - t * t * (3.0f - 2.0f * t));
		}
		return spell;
	}

	float GetMoonLight(const RE::Moon* a_moon)
	{
		if (!a_moon || !a_moon->root || a_moon->root->GetFlags().any(RE::NiAVObject::Flag::kHidden) || !a_moon->moonMesh)
			return 0.0f;
		const auto property = skyrim_cast<RE::BSSkyShaderProperty*>(a_moon->moonMesh->GetGeometryRuntimeData().shaderProperty.get());
		if (!property)
			return 0.0f;
		const auto texture = property->GetBaseTexture();
		const float phase = texture ? kPhaseLight[Util::Moon::GetPhaseFromTexture(texture->name.c_str())] : 1.0f;
		return phase * std::clamp(property->kBlendColor.alpha, 0.0f, 1.0f);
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
	const float strength = flags.any(Flag::kSnow) ? 1.0f : (flags.any(Flag::kCloudy) ? 0.4f : clear);
	// Weathers that hide the sun's glare are too thick for its light to reach the crystals
	return strength * GetGlare(a_weather, 0.35f);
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

float AtmosphericOptics::GetCoronaWeather(const RE::TESWeather* a_weather)
{
	if (!a_weather || a_weather->data.flags.any(RE::TESWeather::WeatherDataFlag::kRainy))
		return 0.0f;
	// Thin cloud lets the moon through and carries a corona; thick overcast hides it
	return GetGlare(a_weather, 0.3f);
}

uint32_t AtmosphericOptics::GetDayIndex(float a_offset)
{
	// The cached global is taken before the game creates its calendar, so ask for it directly
	const auto calendar = RE::Calendar::GetSingleton();
	return calendar ? static_cast<uint32_t>(std::max(std::floor(calendar->GetDaysPassed() + a_offset), 0.0f)) : 0;
}

AtmosphericOptics::DayType AtmosphericOptics::GetDay(Display& o_display, float& o_spell) const
{
	// Days turn at midnight and nights at noon, so neither changes while it is showing
	const bool night = IsNight();
	const uint32_t period = GetDayIndex(night ? 0.5f : 0.0f);
	const uint32_t seed = period * 2u + (night ? 1u : 0u);
	auto roll = [seed](uint32_t salt) { return Roll(seed, salt); };

	// Sun dogs alone and ring days are the common ones, hazy days less so
	const float pick = roll(3);
	DayType type = pick < 0.4f ? DayType::SunDogs : (pick < 0.8f ? DayType::Ring : DayType::Hazy);
	if (roll(2) < settings.RareDisplayChance)
		type = DayType::Full;
	const bool forced = settings.ForcedDisplay > 0;
	const bool front = !forced && settings.FollowWeather && IsFront();
	const bool always = forced || front || !settings.FollowWeather;
	if (forced)
		type = static_cast<DayType>(settings.ForcedDisplay);
	else if (front)
		type = pick < 0.5f ? DayType::Hazy : DayType::Ring;

	// Each day drifts a little toward its neighbour so no two look the same
	const float drift = 0.35f * roll(4);
	switch (type) {
	case DayType::SunDogs:
		o_display = Lerp(kSunDogs, kRing, drift);
		break;
	case DayType::Hazy:
		o_display = Lerp(kHazy, kThin, drift);
		break;
	case DayType::Full:
		o_display = kFull;
		break;
	default:
		o_display = Lerp(kRing, kSunDogs, drift);
		break;
	}
	// Thin cloud greys the display out, whatever the crystals
	o_display = Lerp(o_display, kThin, GetCloudiness());
	// A chosen display or an incoming front shows throughout; otherwise only in passing spells
	const auto calendar = RE::Calendar::GetSingleton();
	const float hours = calendar ? calendar->GetDaysPassed() * 24.0f : 0.0f;
	const float start = night ? period * 24.0f - 6.0f : period * 24.0f + 6.0f;
	o_spell = always ? 1.0f : GetSpell(seed, hours, start);
	return always || roll(1) < settings.HaloDayChance ? type : DayType::None;
}

AtmosphericOptics::CommonBufferData AtmosphericOptics::GetCommonBufferData()
{
	// Physical Sky draws its own halos
	if (!loaded || !settings.Enabled || globals::features::physicalSky.IsRendering()) {
		strength = 0.0f;
		lastUpdate = {};
		return {};
	}

	Display display;
	float spell = 1.0f;
	const bool haloDay = GetDay(display, spell) != DayType::None;
	const float weather = settings.FollowWeather ? GetSkyStrength() : 1.0f;
	const float target = haloDay ? weather * spell : 0.0f;

	// Ease the strength and the crystals so halos fade in and out, and a new day or the turn to night blends
	const auto now = std::chrono::steady_clock::now();
	const bool firstFrame = lastUpdate.time_since_epoch().count() == 0;
	const float delta = firstFrame ? 0.0f : std::clamp(std::chrono::duration<float>(now - lastUpdate).count(), 0.0f, 0.1f);
	lastUpdate = now;
	const float step = kFadeRate * delta;
	strength = firstFrame || !std::isfinite(strength) ? target : strength + std::clamp(target - strength, -step, step);
	shown = firstFrame ? display : Lerp(shown, display, std::min(delta, 1.0f));
	// Snap off only while fading out; a fade-in starts below the threshold
	if (target < kMinStrength && strength < kMinStrength)
		strength = 0.0f;

	CommonBufferData data{};
	data.Crystals = { shown.ring, shown.plates, shown.columns, shown.parhelic };
	data.Look = { shown.washout, shown.wobble, strength, settings.SunBrightness };
	data.Time = static_cast<float>(globals::state->timer);
	SetMoons(data);
	// Coronas come from water cloud, so they still show on days without ice halos
	const bool corona = data.Moons.y > 0.0f && (data.MoonLight.x > 0.0f || data.MoonLight.y > 0.0f);
	data.Enabled = strength > 0.0f || corona ? 1u : 0u;
	return data;
}

void AtmosphericOptics::SetMoons(CommonBufferData& o_data) const
{
	const auto sky = globals::game::sky;
	if (!sky)
		return;
	o_data.MoonLight = { GetMoonLight(sky->masser), GetMoonLight(sky->secunda) };
	// Droplet size is rolled per night, so it holds across midnight
	const float droplet = std::lerp(kDropletMin, kDropletMax, Roll(GetDayIndex(0.5f), 5));
	const float t = std::clamp(sky->currentWeatherPct, 0.0f, 1.0f);
	const float corona = std::lerp(GetCoronaWeather(sky->lastWeather), GetCoronaWeather(sky->currentWeather), t) * settings.CoronaBrightness;
	o_data.Moons = { droplet, corona, settings.PillarBrightness, settings.MoonBrightness };
}

void AtmosphericOptics::DrawSettings()
{
	const char* today[] = { T(TKEY("today_none"), "No halos"), T(TKEY("today_sun_dogs"), "Sun dogs"), T(TKEY("today_ring"), "Ring and sun dogs"),
		T(TKEY("today_hazy"), "Hazy halo"), T(TKEY("today_rare"), "Rare full display") };
	// Brightness sliders read "Off" at zero, since that turns the effect off
	const char* off = T(TKEY("off"), "Off");
	constexpr auto clamp = ImGuiSliderFlags_AlwaysClamp;

	ImGui::Checkbox(T(TKEY("enabled"), "Enabled"), &settings.Enabled);
	if (globals::features::physicalSky.IsRendering())
		ImGui::TextDisabled("%s", T(TKEY("physical_sky_note"), "Physical Sky draws its own halos, so these apply to the vanilla sky."));
	{
		Display display;
		float spell = 1.0f;
		const auto day = GetDay(display, spell);
		ImGui::TextDisabled(T(TKEY("today"), "Today: %s"), today[static_cast<int>(day)]);
		ImGui::TextDisabled(T(TKEY("showing_now"), "Halos in the sky now: %.0f%%"), day == DayType::None ? 0.0f : strength * 100.0f);
		Util::HoverTip(T(TKEY("showing_now_tooltip"), "Follows the weather: strongest on clear days in cold regions, faint in cloud, none in rain or heavy snow."));
	}

	ImGui::SeparatorText(T(TKEY("section_brightness"), "Brightness"));
	ImGui::SliderFloat(T(TKEY("sun_brightness"), "Sun Halos"), &settings.SunBrightness, 0.0f, 2.0f, settings.SunBrightness > 0.0f ? "%.2f" : off, clamp);
	Util::HoverTip(T(TKEY("sun_brightness_tooltip"), "Rings, sun dogs and arcs round the sun. 0 turns them off."));
	ImGui::SliderFloat(T(TKEY("moon_brightness"), "Moon Halos"), &settings.MoonBrightness, 0.0f, 2.0f, settings.MoonBrightness > 0.0f ? "%.2f" : off, clamp);
	Util::HoverTip(T(TKEY("moon_brightness_tooltip"), "Halos round Masser and Secunda. 0 turns them off."));
	ImGui::SliderFloat(T(TKEY("corona_brightness"), "Coronas"), &settings.CoronaBrightness, 0.0f, 2.0f, settings.CoronaBrightness > 0.0f ? "%.2f" : off, clamp);
	Util::HoverTip(T(TKEY("corona_brightness_tooltip"), "Coloured rings hugging the moons through thin cloud. 0 turns them off."));
	ImGui::SliderFloat(T(TKEY("pillar_brightness"), "Light Pillars"), &settings.PillarBrightness, 0.0f, 2.0f, settings.PillarBrightness > 0.0f ? "%.2f" : off, clamp);
	Util::HoverTip(T(TKEY("pillar_brightness_tooltip"), "Columns of light above the low sun and moons. 0 turns them off."));

	ImGui::SeparatorText(T(TKEY("section_display"), "Display"));
	ImGui::RadioButton(T(TKEY("display_natural"), "Natural"), &settings.ForcedDisplay, 0);
	Util::HoverTip(T(TKEY("display_natural_tooltip"), "Halos come and go with the weather, like in real life."));
	ImGui::SameLine();
	ImGui::RadioButton(T(TKEY("display_sun_dogs"), "Always Sun Dogs"), &settings.ForcedDisplay, 1);
	ImGui::SameLine();
	ImGui::RadioButton(T(TKEY("display_ring"), "Always Ring"), &settings.ForcedDisplay, 2);
	ImGui::RadioButton(T(TKEY("display_hazy"), "Always Hazy"), &settings.ForcedDisplay, 3);
	ImGui::SameLine();
	ImGui::RadioButton(T(TKEY("display_full"), "Always Full Show"), &settings.ForcedDisplay, 4);
	ImGui::BeginDisabled(settings.ForcedDisplay > 0);
	Util::PercentageSlider(T(TKEY("halo_day_chance"), "How Often Halos Appear"), &settings.HaloDayChance, 0.0f, 100.0f, "%.0f %%", clamp);
	Util::HoverTip(T(TKEY("halo_day_chance_tooltip"), "How many days and nights show halos when the weather allows it."));
	Util::PercentageSlider(T(TKEY("rare_display_chance"), "How Often It's the Full Show"), &settings.RareDisplayChance, 0.0f, 100.0f, "%.0f %%", clamp);
	Util::HoverTip(T(TKEY("rare_display_chance_tooltip"), "How many halo days get the full display with tangent arcs and the white band."));
	ImGui::EndDisabled();

	ImGui::SeparatorText(T(TKEY("section_behaviour"), "Behaviour"));
	ImGui::Checkbox(T(TKEY("follow_weather"), "Follow Weather"), &settings.FollowWeather);
	Util::HoverTip(T(TKEY("follow_weather_tooltip"), "Off shows halos every day in any weather."));
}

void AtmosphericOptics::LoadSettings(json& o_json)
{
	settings = o_json;

	// Keep hand-edited values inside the slider ranges; a non-finite value falls back to its default
	const Settings defaults{};
	auto sanitize = [](float& value, float fallback, float minValue, float maxValue) {
		value = std::isfinite(value) ? std::clamp(value, minValue, maxValue) : fallback;
	};
	sanitize(settings.SunBrightness, defaults.SunBrightness, 0.0f, 2.0f);
	sanitize(settings.MoonBrightness, defaults.MoonBrightness, 0.0f, 2.0f);
	sanitize(settings.CoronaBrightness, defaults.CoronaBrightness, 0.0f, 2.0f);
	sanitize(settings.PillarBrightness, defaults.PillarBrightness, 0.0f, 2.0f);
	sanitize(settings.HaloDayChance, defaults.HaloDayChance, 0.0f, 1.0f);
	sanitize(settings.RareDisplayChance, defaults.RareDisplayChance, 0.0f, 1.0f);
	settings.ForcedDisplay = std::clamp(settings.ForcedDisplay, 0, static_cast<int>(DayType::Full));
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
