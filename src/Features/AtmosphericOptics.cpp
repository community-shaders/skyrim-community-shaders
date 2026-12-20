#include "AtmosphericOptics.h"

#include "Features/PhysicalSky.h"
#include "Globals.h"
#include "I18n/I18n.h"
#include "SkySync.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/Publication.h"
#include "State.h"
#include "Utils/Hash.h"
#include "Utils/Moon.h"

#include <array>
#include <cmath>
#include <optional>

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
	constexpr float kSpellStartHour = 6.0f;    // half days run 6 to 18 and 18 to 6
	constexpr float kSpellFirst = 1.0f;        // spells start 1 to 11 hours into the half day
	constexpr float kSpellLast = 11.0f;
	constexpr float kSpellMinHours = 1.0f;  // each spell lasts 1 to 4 hours
	constexpr float kSpellMaxHours = 4.0f;
	constexpr std::array<float, 3> kSpellChance{ 1.0f, 0.6f, 0.3f };  // chance of a first, second and third spell

	constexpr float kSunDogsShare = 0.4f;  // the share of halo days that are sun dog days, then ring days, then hazy
	constexpr float kRingShare = 0.4f;
	constexpr float kDayDrift = 0.35f;             // how far a day can drift toward its neighbouring display
	constexpr float kTimeSkipDays = 1.0f / 48.0f;  // a jump of over half an hour (wait, sleep, travel) snaps the halos

	constexpr float kDropletMin = 8.0f;  // cloud droplet sizes in micrometres; smaller ones spread wider rings
	constexpr float kDropletMax = 22.0f;

	// Seen brightness of each phase next to full; the moon dims far faster than it shrinks
	constexpr std::array<float, RE::Moon::Phases::Phase::kTotal> kPhaseLight{ 1.0f, 0.35f, 0.1f, 0.03f, 0.0f, 0.03f, 0.1f, 0.35f };

	/** @brief Blends two displays. */
	Display Lerp(const Display& a, const Display& b, float t)
	{
		return { std::lerp(a.ring, b.ring, t), std::lerp(a.plates, b.plates, t), std::lerp(a.columns, b.columns, t),
			std::lerp(a.parhelic, b.parhelic, t), std::lerp(a.washout, b.washout, t), std::lerp(a.wobble, b.wobble, t) };
	}

	/** @brief Sun glare of a weather above the halo floor, scaled to 0 to 1 over a_range. */
	float GetGlare(const RE::TESWeather* a_weather, float a_range)
	{
		const float glare = static_cast<float>(a_weather->data.sunGlare) / 255.0f;
		return std::clamp((glare - kGlareFloor) / a_range, 0.0f, 1.0f);
	}

	/** @brief Adds up the chance of all weathers in a list and of those that bring snow. */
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

	/** @brief Share of the local weather chances that bring snow; none until the weather lists are known. Game thread. */
	std::optional<float> GetColdness(RE::TESObjectCELL* a_cell, const RE::Sky& a_sky)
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
		if (total <= 0.0f && a_sky.currentClimate)
			CountSnow(a_sky.currentClimate->weatherList, snow, total);
		return total > 0.0f ? std::optional(snow / total) : std::nullopt;
	}

	/** @brief A per-weather value blended from the last weather to the current one. */
	template <class F>
	float BlendWeathers(const RE::Sky* a_sky, F&& a_value)
	{
		return std::lerp(a_value(a_sky->lastWeather), a_value(a_sky->currentWeather), std::clamp(a_sky->currentWeatherPct, 0.0f, 1.0f));
	}

	/** @brief Cloudy weather share of the sky, blended through the transition. Game thread. */
	float GetCloudiness(const RE::Sky& a_sky)
	{
		return BlendWeathers(&a_sky, [](const RE::TESWeather* w) {
			return w && w->data.flags.any(RE::TESWeather::WeatherDataFlag::kCloudy) ? 1.0f : 0.0f;
		});
	}

	/** @brief Thin cirrostratus runs ahead of rain and snow, so a halo shows while the weather turns. Game thread. */
	bool IsFront(const RE::Sky& a_sky)
	{
		using Flag = RE::TESWeather::WeatherDataFlag;
		auto wet = [](const RE::TESWeather* w) { return w && w->data.flags.any(Flag::kRainy, Flag::kSnow); };
		return a_sky.currentWeatherPct < 1.0f && wet(a_sky.currentWeather) && !wet(a_sky.lastWeather);
	}

	/** @brief True once the sun is low enough for the moons to take over. Game thread. */
	bool IsNight(const RE::Sky& a_sky)
	{
		return globals::features::skySync.GetCelestialDirection(&a_sky, SkySync::Caster::Sun).z < kNightSunHeight;
	}

	/** @brief Halos come and go as cirrus drifts over: one to three spells of a few hours in each half day. */
	float GetSpell(uint32_t a_seed, float a_hours, float a_start)
	{
		float spell = 0.0f;
		for (uint32_t i = 0; i < kSpellChance.size(); ++i) {
			if (Util::Random01(a_seed, 10 + i) > kSpellChance[i])
				continue;
			const float center = a_start + std::lerp(kSpellFirst, kSpellLast, Util::Random01(a_seed, 20 + i));
			const float half = 0.5f * std::lerp(kSpellMinHours, kSpellMaxHours, Util::Random01(a_seed, 30 + i));
			const float t = std::clamp((std::abs(a_hours - center) - half) / kSpellFadeHours, 0.0f, 1.0f);
			spell = std::max(spell, 1.0f - t * t * (3.0f - 2.0f * t));
		}
		return spell;
	}

	/** @brief A moon's seen brightness from its phase and fade, 0 when hidden. Game thread. */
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

float AtmosphericOptics::GetSkyStrength(const RE::Sky& a_sky, const RE::PlayerCharacter* a_player)
{
	if (a_sky.mode.get() != RE::Sky::Mode::kFull)
		return 0.0f;
	// Region weather lists only change with the cell, so the coldness is worked out once per cell
	const auto cell = a_player ? a_player->GetParentCell() : nullptr;
	if (cell != coldnessCell) {
		if (const auto known = GetColdness(cell, a_sky)) {
			coldnessCell = cell;
			coldness = *known;
		}
	}
	return BlendWeathers(&a_sky, [this](const RE::TESWeather* w) { return GetWeatherStrength(w, coldness); });
}

float AtmosphericOptics::GetCoronaWeather(const RE::TESWeather* a_weather)
{
	if (!a_weather || a_weather->data.flags.any(RE::TESWeather::WeatherDataFlag::kRainy))
		return 0.0f;
	// Thin cloud lets the moon through and carries a corona; thick overcast hides it
	return GetGlare(a_weather, 0.3f);
}

uint32_t AtmosphericOptics::GetDayIndex(float a_days, float a_offset)
{
	return static_cast<uint32_t>(std::max(std::floor(a_days + a_offset), 0.0f));
}

AtmosphericOptics::DayType AtmosphericOptics::GetDay(const Block& a_frame, float a_days, Display& o_display, float& o_spell) const
{
	// Days turn at midnight and nights at noon, so neither changes while it is showing
	const bool night = a_frame.night;
	const uint32_t period = GetDayIndex(a_days, night ? 0.5f : 0.0f);
	const uint32_t seed = period * 2u + (night ? 1u : 0u);
	auto roll = [seed](uint32_t salt) { return Util::Random01(seed, salt); };

	// Sun dogs alone and ring days are the common ones, hazy days less so
	const float pick = roll(3);
	DayType type = pick < kSunDogsShare ? DayType::SunDogs : (pick < kSunDogsShare + kRingShare ? DayType::Ring : DayType::Hazy);
	if (roll(2) < settings.RareDisplayChance)
		type = DayType::Full;
	const bool forced = settings.ForcedDisplay > 0;
	const bool front = !forced && settings.FollowWeather && a_frame.front;
	const bool always = forced || front || !settings.FollowWeather;
	if (forced)
		type = static_cast<DayType>(settings.ForcedDisplay);
	else if (front)
		type = pick < 0.5f ? DayType::Hazy : DayType::Ring;

	// Each day drifts a little toward its neighbour so no two look the same
	const float drift = kDayDrift * roll(4);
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
	o_display = Lerp(o_display, kThin, a_frame.cloudiness);
	// A chosen display or an incoming front shows throughout; otherwise only in passing spells
	const float hours = a_days * 24.0f;
	const float start = period * 24.0f + (night ? -kSpellStartHour : kSpellStartHour);
	o_spell = always ? 1.0f : GetSpell(seed, hours, start);
	return always || roll(1) < settings.HaloDayChance ? type : DayType::None;
}

void AtmosphericOptics::PostPostLoad()
{
	Snapshot::RegisterCapture(&AtmosphericOptics::Capture);
}

void AtmosphericOptics::Capture(Snapshot::Builder& a_builder)
{
	auto& optics = globals::features::atmosphericOptics;
	if (!optics.loaded)
		return;
	Block block{};
	const auto* player = CS_ENGINE_READ(Player, CapturePoint, RE::PlayerCharacter::GetSingleton());
	const auto worldspace = player ? player->GetWorldspace() : nullptr;
	if (worldspace != optics.realmWorldspace) {
		optics.realmWorldspace = worldspace;
		optics.inOtherRealm = Util::IsWorldspaceListed(Util::kOtherRealms, worldspace);
	}
	block.inOtherRealm = optics.inOtherRealm;
	if (const auto* sky = CS_ENGINE_READ(Sky, CapturePoint, globals::game::sky)) {
		block.sky = true;
		block.night = IsNight(*sky);
		block.front = IsFront(*sky);
		block.skyStrength = optics.GetSkyStrength(*sky, player);
		block.cloudiness = GetCloudiness(*sky);
		block.coronaWeather = BlendWeathers(sky, GetCoronaWeather);
		block.masserLight = GetMoonLight(sky->masser);
		block.secundaLight = GetMoonLight(sky->secunda);
	}
	a_builder.Set(std::move(block));
}

AtmosphericOptics::CommonBufferData AtmosphericOptics::GetCommonBufferData()
{
	// Before the first capture, the values of a game without a sky
	static const Block kNoSky{};
	const Block* captured = Snapshot::CurrentBlock<Block>();
	const Block& frame = captured ? *captured : kNoSky;
	const auto& snapshot = Snapshot::Current();
	const float days = snapshot ? snapshot->gameDaysPassed : 0.0f;

	Display display;
	float spell = 1.0f;
	const DayType day = GetDay(frame, days, display, spell);
	today.store(day, std::memory_order_relaxed);
	// Off under Physical Sky and in realms with their own sky
	if (!loaded || !settings.Enabled || frame.inOtherRealm || globals::features::physicalSky.IsRendering()) {
		strength = 0.0f;
		lastUpdate = {};
		return {};
	}

	const bool haloDay = day != DayType::None;
	const float weather = settings.FollowWeather ? frame.skyStrength : 1.0f;
	const float target = haloDay ? weather * spell : 0.0f;

	// Ease the strength and the crystals so halos fade in and out, and a new day or the turn to night blends
	const auto now = std::chrono::steady_clock::now();
	const bool snap = lastUpdate.time_since_epoch().count() == 0 || std::abs(days - lastDays) > kTimeSkipDays;
	lastDays = days;
	const float delta = snap ? 0.0f : std::clamp(std::chrono::duration<float>(now - lastUpdate).count(), 0.0f, 0.1f);
	lastUpdate = now;
	const float step = kFadeRate * delta;
	strength = snap || !std::isfinite(strength) ? target : strength + std::clamp(target - strength, -step, step);
	shown = snap ? display : Lerp(shown, display, std::min(delta, 1.0f));
	// Snap off only while fading out; a fade-in starts below the threshold
	if (target < kMinStrength && strength < kMinStrength)
		strength = 0.0f;

	CommonBufferData data{};
	data.Crystals = float4{ shown.ring, shown.plates, shown.columns, shown.parhelic };
	data.Look = float4{ shown.washout, shown.wobble, strength, settings.SunBrightness };
	data.Time = static_cast<float>(globals::state->Timer());
	SetMoons(frame, days, data);
	// Coronas come from water cloud, so they still show on days without ice halos
	const bool corona = data.Moons.y > 0.0f && (data.MoonLight.x > 0.0f || data.MoonLight.y > 0.0f);
	data.Enabled = strength > 0.0f || corona ? 1u : 0u;
	return data;
}

void AtmosphericOptics::SetMoons(const Block& a_frame, float a_days, CommonBufferData& o_data) const
{
	if (!a_frame.sky)
		return;
	o_data.MoonLight = float2{ a_frame.masserLight, a_frame.secundaLight };
	// Droplet size is rolled per night, so it holds across midnight
	const float droplet = std::lerp(kDropletMin, kDropletMax, Util::Random01(GetDayIndex(a_days, 0.5f), 5));
	const float corona = a_frame.coronaWeather * settings.CoronaBrightness;
	o_data.Moons = float4{ droplet, corona, settings.PillarBrightness, settings.MoonBrightness };
}

void AtmosphericOptics::DrawSettings()
{
	const char* dayNames[] = { T(TKEY("today_none"), "No halos"), T(TKEY("today_sun_dogs"), "Sun dogs"), T(TKEY("today_ring"), "Ring and sun dogs"),
		T(TKEY("today_hazy"), "Hazy halo"), T(TKEY("today_rare"), "Rare full display") };
	// Brightness sliders read "Off" at zero, since that turns the effect off
	const char* off = T(TKEY("off"), "Off");
	constexpr auto clamp = ImGuiSliderFlags_AlwaysClamp;

	ImGui::Checkbox(T(TKEY("enabled"), "Enabled"), &settings.Enabled);
	if (globals::features::physicalSky.IsRendering())
		ImGui::TextDisabled("%s", T(TKEY("physical_sky_note"), "Halos are off while Physical Sky renders the sky."));
	{
		const auto day = today.load(std::memory_order_relaxed);
		ImGui::TextDisabled(T(TKEY("today"), "Today: %s"), dayNames[static_cast<int>(day)]);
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
	// Literal values so the scene settings catalog can read them; they must match DayType
	static_assert(static_cast<int>(DayType::SunDogs) == 1 && static_cast<int>(DayType::Ring) == 2 && static_cast<int>(DayType::Hazy) == 3 && static_cast<int>(DayType::Full) == 4);
	ImGui::RadioButton(T(TKEY("display_natural"), "Natural"), &settings.ForcedDisplay, 0);
	Util::HoverTip(T(TKEY("display_natural_tooltip"), "Halos come and go with the weather, like in real life."));
	ImGui::SameLine();
	ImGui::RadioButton(T(TKEY("display_sun_dogs"), "Always Sun Dogs"), &settings.ForcedDisplay, 1);
	ImGui::SameLine();
	ImGui::RadioButton(T(TKEY("display_ring"), "Always Ring"), &settings.ForcedDisplay, 2);
	ImGui::RadioButton(T(TKEY("display_hazy"), "Always Hazy"), &settings.ForcedDisplay, 3);
	ImGui::SameLine();
	ImGui::RadioButton(T(TKEY("display_full"), "Always Full Show"), &settings.ForcedDisplay, 4);
	{
		// With Follow Weather off every day shows halos, so only the full show chance still applies
		auto _ = Util::DisableGuard(settings.ForcedDisplay > 0 || !settings.FollowWeather);
		Util::PercentageSlider(T(TKEY("halo_day_chance"), "How Often Halos Appear"), &settings.HaloDayChance, 0.0f, 100.0f, "%.0f %%", clamp);
		Util::HoverTip(T(TKEY("halo_day_chance_tooltip"), "How many days and nights show halos when the weather allows it."));
	}
	{
		auto _ = Util::DisableGuard(settings.ForcedDisplay > 0);
		Util::PercentageSlider(T(TKEY("rare_display_chance"), "How Often It's the Full Show"), &settings.RareDisplayChance, 0.0f, 100.0f, "%.0f %%", clamp);
		Util::HoverTip(T(TKEY("rare_display_chance_tooltip"), "How many halo days get the full display with tangent arcs and the white band."));
	}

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
