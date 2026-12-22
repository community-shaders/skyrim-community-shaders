#include "ProceduralAurora.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/Publication.h"

#include "CSEditor/SceneManager/SceneWidgetInterceptor.h"
#include "Effects11.h"
#include "Globals.h"
#include "I18n/I18n.h"
#include "Menu.h"
#include "RenderGraph/FrameClock.h"
#include "State.h"
#include "Utils/DebugSection.h"
#include "Utils/GameThread.h"
#include "Utils/Hash.h"

#include <cmath>
#include <numbers>

#define I18N_KEY_PREFIX "feature.procedural_aurora."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	ProceduralAurora::Settings,
	Enabled,
	Brightness,
	Speed,
	RayStrength,
	Softness,
	Haze,
	Nebula,
	FringeAmount,
	CrownStart,
	NewPatternEachNight,
	GreatStormChance,
	SurpriseColors,
	CoronaMode,
	CoronaStrength,
	CurtainCount,
	CurtainSize,
	FringeColor,
	BodyColor,
	CrownColor,
	DisabledWorldspaces)

namespace
{
	struct ColorPreset
	{
		std::array<float, 3> fringe;
		std::array<float, 3> body;
		std::array<float, 3> crown;
		float fringeAmount;
		float crownStart;
	};

	// Lower edge, middle and top colors. Order matches PresetName.
	constexpr std::array<ColorPreset, 7> kColorPresets = { {
		{ { 0.70f, 1.00f, 0.50f }, { 0.15f, 1.00f, 0.45f }, { 1.00f, 0.28f, 0.42f }, 0.75f, 0.22f },  // Classic
		{ { 0.60f, 1.00f, 0.75f }, { 0.05f, 0.95f, 0.40f }, { 0.05f, 0.55f, 0.90f }, 0.60f, 0.25f },  // Emerald
		{ { 0.90f, 0.98f, 1.00f }, { 0.10f, 0.85f, 1.00f }, { 0.22f, 0.25f, 1.00f }, 0.65f, 0.22f },  // Glacier
		{ { 1.00f, 0.30f, 0.80f }, { 0.25f, 0.45f, 1.00f }, { 0.55f, 0.06f, 0.18f }, 0.80f, 0.20f },  // Nebula
		{ { 1.00f, 0.60f, 0.80f }, { 0.95f, 0.15f, 0.30f }, { 0.28f, 0.05f, 0.55f }, 0.75f, 0.22f },  // Crimson Storm
		{ { 1.00f, 0.50f, 0.80f }, { 0.55f, 0.30f, 1.00f }, { 0.08f, 0.22f, 0.65f }, 0.75f, 0.22f },  // Twilight
		{ { 1.00f, 0.78f, 0.30f }, { 1.00f, 0.30f, 0.55f }, { 0.30f, 0.10f, 0.60f }, 0.80f, 0.22f },  // Ember Veil
	} };

	const char* PresetName(int index)
	{
		switch (index) {
		case 0:
			return T(TKEY("preset_classic"), "Classic (lime / green / red)");
		case 1:
			return T(TKEY("preset_emerald"), "Emerald (mint / emerald / blue)");
		case 2:
			return T(TKEY("preset_glacier"), "Glacier (ice white / cyan / deep blue)");
		case 3:
			return T(TKEY("preset_nebula"), "Nebula (pink / blue / red)");
		case 4:
			return T(TKEY("preset_crimson_storm"), "Crimson Storm (pink / red / deep purple)");
		case 5:
			return T(TKEY("preset_twilight"), "Twilight (pink / violet / blue)");
		case 6:
			return T(TKEY("preset_ember_veil"), "Ember Veil (gold / pink / violet)");
		default:
			return T(TKEY("preset_custom"), "Custom");
		}
	}

	constexpr int kMaxCurtains = 7;  // RibbonCount + DistantCount in ProceduralAurora.hlsli

	// Values behind each simple choice; the last choice of every row is Custom
	constexpr std::array kMotionSpeed = { 0.15f, 0.3f, 0.55f };
	constexpr std::array<std::array<float, 2>, 3> kDetail = { { { 0.6f, 0.1f }, { 0.35f, 0.3f }, { 0.25f, 0.7f } } };  // softness, ray strength
	constexpr std::array kStormChance = { 0.08f, 0.2f, 0.45f };
	constexpr int kCustom = 3;
	constexpr int kSurprise = 7;  // colors combo: the presets, then Surprise me, then Custom

	bool Near(float a, float b) { return std::abs(a - b) < 0.002f; }

	// A compact row of choice buttons with its label on the right; returns the choice clicked, or -1
	int ChoiceRow(const char* id, const char* label, std::initializer_list<const char*> options, int selected, const char* tooltip)
	{
		std::vector<Util::Segment> segments(options.size());
		size_t i = 0;
		for (const char* option : options)
			segments[i++].label = option;
		const int clicked = Util::SegmentedControl(id, segments, selected);
		Util::HoverTip(tooltip);
		const float rowHeight = ImGui::GetItemRectSize().y;
		ImGui::SameLine(0.0f, ImGui::GetStyle().ItemInnerSpacing.x);
		ImGui::SetCursorPosY(ImGui::GetCursorPosY() + std::max(0.0f, (rowHeight - ImGui::GetTextLineHeight()) * 0.5f));  // centre the label on the buttons
		ImGui::TextUnformatted(label);
		Util::HoverTip(tooltip);
		return clicked;
	}

	// The preset name without its color list
	std::string ShortName(const char* name)
	{
		std::string text = name;
		if (const auto cut = text.find(" ("); cut != std::string::npos)
			text.resize(cut);
		return text;
	}

	bool SameColor(const std::array<float, 3>& a, const std::array<float, 3>& b)
	{
		for (size_t i = 0; i < 3; i++)
			if (std::abs(a[i] - b[i]) > 0.002f)
				return false;
		return true;
	}

	// OKLCh (lightness, chroma, hue in radians) of a display-space color, with dim colors lifted toward an even
	// lightness so blues and purples glow as strongly as greens
	std::array<float, 3> ToAuroraLch(const std::array<float, 3>& color)
	{
		const float r = std::pow(std::clamp(color[0], 0.0f, 1.0f), 2.2f);
		const float g = std::pow(std::clamp(color[1], 0.0f, 1.0f), 2.2f);
		const float b = std::pow(std::clamp(color[2], 0.0f, 1.0f), 2.2f);
		const float l = std::cbrt(0.4122214708f * r + 0.5363325363f * g + 0.0514459929f * b);
		const float m = std::cbrt(0.2119034982f * r + 0.6806995451f * g + 0.1073969566f * b);
		const float s = std::cbrt(0.0883024619f * r + 0.2817188376f * g + 0.6299787005f * b);
		float lightness = 0.2104542553f * l + 0.7936177850f * m - 0.0040720468f * s;
		const float labA = 1.9779984951f * l - 2.4285922050f * m + 0.4505937099f * s;
		const float labB = 0.0259040371f * l + 0.7827717662f * m - 0.8086757660f * s;
		constexpr float evenLightness = 0.72f;
		if (lightness < evenLightness)
			lightness += (evenLightness - lightness) * 0.5f;
		return { lightness, std::hypot(labA, labB), std::atan2(labB, labA) };
	}

	// Display-space color of an OKLCh color, as OkLabToDisplay(LchToLab()) in ProceduralAurora.hlsli computes it
	std::array<float, 3> LchToDisplay(const std::array<float, 3>& lch)
	{
		const float labA = lch[1] * std::cos(lch[2]);
		const float labB = lch[1] * std::sin(lch[2]);
		const float l = lch[0] + 0.3963377774f * labA + 0.2158037573f * labB;
		const float m = lch[0] - 0.1055613458f * labA - 0.0638541728f * labB;
		const float s = lch[0] - 0.0894841775f * labA - 1.2914855480f * labB;
		const float l3 = l * l * l;
		const float m3 = m * m * m;
		const float s3 = s * s * s;
		auto toDisplay = [](float linear) { return std::pow(std::max(linear, 0.0f), 1.0f / 2.2f); };
		return { toDisplay(4.0767416621f * l3 - 3.3077115913f * m3 + 0.2309699292f * s3),
			toDisplay(-1.2684380046f * l3 + 2.6097574011f * m3 - 0.3413193965f * s3),
			toDisplay(-0.0041960863f * l3 - 0.7034186147f * m3 + 1.7076147010f * s3) };
	}

	// The shader's hash and value noise, for the values that change once a frame rather than per pixel
	float Frac(float x) { return x - std::floor(x); }

	float Hash11(float p)
	{
		p = Frac(p * 0.1031f);
		p *= p + 33.33f;
		p *= p + p;
		return Frac(p);
	}

	float Hash21(float x, float y)
	{
		float a = Frac(x * 0.1031f), b = Frac(y * 0.1031f), c = Frac(x * 0.1031f);
		const float d = a * (b + 33.33f) + b * (c + 33.33f) + c * (a + 33.33f);
		a += d;
		b += d;
		c += d;
		return Frac((a + b) * c);
	}

	float Noise(float x, float y)
	{
		const float ix = std::floor(x), iy = std::floor(y);
		const float fx = x - ix, fy = y - iy;
		const float wx = fx * fx * (3.0f - 2.0f * fx), wy = fy * fy * (3.0f - 2.0f * fy);
		const float top = std::lerp(Hash21(ix, iy), Hash21(ix + 1.0f, iy), wx);
		const float bottom = std::lerp(Hash21(ix, iy + 1.0f), Hash21(ix + 1.0f, iy + 1.0f), wx);
		return std::lerp(top, bottom, wy);
	}

	float SmoothStep(float edge0, float edge1, float x)
	{
		const float t = std::clamp((x - edge0) / (edge1 - edge0), 0.0f, 1.0f);
		return t * t * (3.0f - 2.0f * t);
	}

	// Unwraps hue relative to reference along the shorter way round, unless that crosses yellow while neither end is
	// warm; then the other way, through cyan and blue, as real auroras shade
	float RouteHue(float reference, float hue)
	{
		constexpr float pi = std::numbers::pi_v<float>;
		constexpr float yellow = 95.0f * pi / 180.0f;
		auto isWarm = [=](float h) {
			const float wrapped = std::fmod(std::fmod(h, 2.0f * pi) + 2.0f * pi, 2.0f * pi);
			return wrapped >= 50.0f * pi / 180.0f && wrapped <= 125.0f * pi / 180.0f;
		};
		while (hue - reference > pi)
			hue -= 2.0f * pi;
		while (hue - reference < -pi)
			hue += 2.0f * pi;
		const float low = std::min(reference, hue);
		const float high = std::max(reference, hue);
		bool crossesYellow = false;
		for (int k = -2; k <= 2; k++) {
			const float centre = yellow + 2.0f * pi * static_cast<float>(k);
			crossesYellow = crossesYellow || (low < centre && centre < high);
		}
		if (crossesYellow && !isWarm(reference) && !isWarm(hue))
			hue += hue > reference ? -2.0f * pi : 2.0f * pi;
		return hue;
	}
}

int ProceduralAurora::MatchPreset() const
{
	for (size_t i = 0; i < kColorPresets.size(); i++) {
		const auto& preset = kColorPresets[i];
		if (SameColor(settings.FringeColor, preset.fringe) && SameColor(settings.BodyColor, preset.body) && SameColor(settings.CrownColor, preset.crown))
			return static_cast<int>(i);
	}
	return -1;
}

void ProceduralAurora::ApplyPreset(int index)
{
	if (index < 0 || index >= static_cast<int>(kColorPresets.size()))
		return;
	const auto& preset = kColorPresets[static_cast<size_t>(index)];
	settings.FringeColor = preset.fringe;
	settings.BodyColor = preset.body;
	settings.CrownColor = preset.crown;
	settings.FringeAmount = preset.fringeAmount;
	settings.CrownStart = preset.crownStart;
}

bool ProceduralAurora::IsActive() const
{
	return loaded && settings.Enabled && !globals::features::effects11.OwnsFeature(E11Handoff::Feature::ProceduralAurora);
}

float ProceduralAurora::GetCoronaAmount(float storm) const
{
	switch (settings.CoronaMode) {
	case 0:
		return 0.0f;
	case 2:
		return settings.CoronaStrength * std::lerp(0.6f, 1.0f, storm);
	default:
		{
			const float t = std::clamp((storm - 0.3f) / 0.5f, 0.0f, 1.0f);
			return settings.CoronaStrength * t * t * (3.0f - 2.0f * t);
		}
	}
}

void ProceduralAurora::DrawTonight(const Night& night)
{
	const char* strength = night.storm >= 0.8f ? T(TKEY("night_storm"), "Great Storm") : (night.storm >= 0.45f ? T(TKEY("night_active"), "Active") : T(TKEY("night_quiet"), "Quiet"));
	ImGui::TextDisabled("%s", T(TKEY("tonight"), "Tonight"));
	ImGui::SameLine();
	Util::Badge(strength, night.storm >= 0.8f ? Util::Colors::GetWarning() : Util::Colors::GetSecondary());
	ImGui::SameLine();
	Util::Badge(ShortName(PresetName(night.colorPreset >= 0 ? night.colorPreset : MatchPreset())).c_str(), Util::Colors::GetSecondary());
	if (GetCoronaAmount(night.storm) > 0.3f) {
		ImGui::SameLine();
		Util::Badge(T(TKEY("tonight_corona"), "Corona"), Util::Colors::GetInfo());
	}
	ImGui::SameLine();
	const bool visible = auroraVisibility >= kMinVisibility;
	Util::Badge(visible ? T(TKEY("visible_now"), "Visible Now") : T(TKEY("not_visible_now"), "Not in the Sky Now"), visible ? Util::Colors::GetSuccess() : Util::Colors::GetDisabled());
	Util::HoverTip(T(TKEY("visible_now_tooltip"), "Follows the vanilla aurora, which depends on the weather and time of day."));
	ImGui::SameLine();
	if (Util::Button(previewing ? T(TKEY("stop_preview"), "Stop Preview") : T(TKEY("preview"), "Preview Now")))
		previewing = !previewing;
	Util::HoverTip(T(TKEY("preview_tooltip"), "Shows the aurora right now, whatever the weather or time. Stops when the menu closes."));
}

void ProceduralAurora::DrawSettings()
{
	const bool managedByEffects11 = globals::features::effects11.OwnsFeature(E11Handoff::Feature::ProceduralAurora);
	const Util::LockedSection enbLock(managedByEffects11,
		T("common.settings_managed_by_enb", "This setting is managed by Effects 11."));
	const Util::DefaultsWhileActive<Settings> shownDefaults(settings, managedByEffects11);
	// A scene page binds only the sliders, so it shows them all and skips the choices that write several at once
	const bool scenePage = SceneWidgetInterceptor::IsArmed();
	if (!scenePage)
		lastMenuDraw = std::chrono::steady_clock::now();

	ImGui::Checkbox(T(TKEY("enabled"), "Enabled"), &settings.Enabled);
	if (!scenePage)
		DrawTonight(GetNight());
	ImGui::Spacing();

	Util::SeparatorTextWithFont(T(TKEY("section_look"), "Look"), Menu::FontRole::Subheading);
	// Colors: the preset list, then the three colors as swatches; editing one makes the colors Custom
	const int matched = MatchPreset();
	const char* colorsTip = T(TKEY("preset_tooltip"), "The aurora's colors. Click a swatch to change it, or pick Surprise Me for a new preset each night.");
	const float swatches = 3.0f * (ImGui::GetFrameHeight() + ImGui::GetStyle().ItemInnerSpacing.x);
	if (!scenePage) {
		const int current = settings.SurpriseColors ? kSurprise : (customColors || matched < 0 ? -1 : matched);
		const char* surprise = T(TKEY("preset_surprise"), "Surprise Me (changes each night)");
		ImGui::SetNextItemWidth(std::max(ImGui::CalcItemWidth() - swatches, ImGui::GetFrameHeight() * 4.0f));
		if (ImGui::BeginCombo("##colors", current == kSurprise ? surprise : PresetName(current))) {
			for (int i = 0; i <= kSurprise + 1; i++) {
				const int choice = i > kSurprise ? -1 : i;
				const bool selected = choice == current;
				if (ImGui::Selectable(choice == kSurprise ? surprise : PresetName(choice), selected)) {
					settings.SurpriseColors = choice == kSurprise;
					customColors = choice < 0;
					ApplyPreset(choice);
				}
				if (selected)
					ImGui::SetItemDefaultFocus();
			}
			ImGui::EndCombo();
		}
		Util::HoverTip(colorsTip);
		ImGui::SameLine(0.0f, ImGui::GetStyle().ItemInnerSpacing.x);
	}
	{
		auto _ = Util::DisableGuard(settings.SurpriseColors && !scenePage);
		constexpr ImGuiColorEditFlags swatch = ImGuiColorEditFlags_NoInputs | ImGuiColorEditFlags_NoLabel | ImGuiColorEditFlags_NoTooltip;
		const float gap = ImGui::GetStyle().ItemInnerSpacing.x;
		if (ImGui::ColorEdit3(T(TKEY("fringe_color"), "Lower Edge"), settings.FringeColor.data(), swatch) && !scenePage)
			settings.SurpriseColors = false;
		Util::HoverTip(T(TKEY("fringe_color"), "Lower Edge"));
		ImGui::SameLine(0.0f, gap);
		if (ImGui::ColorEdit3(T(TKEY("body_color"), "Middle"), settings.BodyColor.data(), swatch) && !scenePage)
			settings.SurpriseColors = false;
		Util::HoverTip(T(TKEY("body_color"), "Middle"));
		ImGui::SameLine(0.0f, gap);
		if (ImGui::ColorEdit3(T(TKEY("crown_color"), "Top"), settings.CrownColor.data(), swatch) && !scenePage)
			settings.SurpriseColors = false;
		Util::HoverTip(T(TKEY("crown_color"), "Top"));
	}
	ImGui::SameLine(0.0f, ImGui::GetStyle().ItemInnerSpacing.x);
	ImGui::TextUnformatted(T(TKEY("preset"), "Colors"));
	Util::HoverTip(colorsTip);

	ImGui::SliderFloat(T(TKEY("brightness"), "Brightness"), &settings.Brightness, 0.0f, 3.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	Util::HoverTip(T(TKEY("brightness_tooltip"), "How bright the aurora glows."));

	const char* size = settings.CurtainSize < 0.7f ? T(TKEY("size_small"), "Small") : (settings.CurtainSize > 1.1f ? T(TKEY("size_large"), "Large") : T(TKEY("size_medium"), "Medium"));
	ImGui::SliderFloat(T(TKEY("curtain_size"), "Size"), &settings.CurtainSize, 0.5f, 1.5f, size, ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_NoRoundToFormat);
	Util::HoverTip(T(TKEY("curtain_size_tooltip"), "How big the curtains look in the sky."));

	// Detail
	int detail = kCustom;
	for (int i = 0; i < kCustom; i++)
		if (Near(settings.Softness, kDetail[i][0]) && Near(settings.RayStrength, kDetail[i][1]))
			detail = i;
	if (customDetail)
		detail = kCustom;
	if (!scenePage) {
		const int clicked = ChoiceRow("##detail", T(TKEY("detail"), "Detail"),
			{ T(TKEY("detail_soft"), "Soft"), T(TKEY("detail_balanced"), "Balanced"), T(TKEY("detail_crisp"), "Crisp"), T(TKEY("custom"), "Custom") },
			detail, T(TKEY("detail_tooltip"), "How soft or sharp the curtains and rays look."));
		if (clicked >= 0) {
			customDetail = clicked == kCustom;
			if (clicked < kCustom) {
				settings.Softness = kDetail[clicked][0];
				settings.RayStrength = kDetail[clicked][1];
			}
			detail = clicked;
		}
	}
	if (scenePage || detail == kCustom) {
		ImGui::Indent();
		ImGui::SliderFloat(T(TKEY("softness"), "Softness"), &settings.Softness, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		ImGui::SliderFloat(T(TKEY("ray_strength"), "Ray Strength"), &settings.RayStrength, 0.0f, 2.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		ImGui::Unindent();
	}

	ImGui::Spacing();
	Util::SeparatorTextWithFont(T(TKEY("section_activity"), "Activity"), Menu::FontRole::Subheading);
	// Motion
	int motion = kCustom;
	for (int i = 0; i < kCustom; i++)
		if (Near(settings.Speed, kMotionSpeed[i]))
			motion = i;
	if (customMotion)
		motion = kCustom;
	if (!scenePage) {
		const int clicked = ChoiceRow("##motion", T(TKEY("motion"), "Motion"),
			{ T(TKEY("motion_calm"), "Calm"), T(TKEY("motion_natural"), "Natural"), T(TKEY("motion_lively"), "Lively"), T(TKEY("custom"), "Custom") },
			motion, T(TKEY("motion_tooltip"), "How fast the curtains move and ripple."));
		if (clicked >= 0) {
			customMotion = clicked == kCustom;
			if (clicked < kCustom)
				settings.Speed = kMotionSpeed[clicked];
			motion = clicked;
		}
	}
	if (scenePage || motion == kCustom) {
		ImGui::Indent();
		ImGui::SliderFloat(T(TKEY("speed"), "Speed"), &settings.Speed, 0.0f, 2.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		ImGui::Unindent();
	}

	// Strong nights, which only change from night to night when each night is new
	{
		auto _ = Util::DisableGuard(!settings.NewPatternEachNight && !scenePage);
		int storms = kCustom;
		for (int i = 0; i < kCustom; i++)
			if (Near(settings.GreatStormChance, kStormChance[i]))
				storms = i;
		if (customStorms)
			storms = kCustom;
		if (!scenePage) {
			const int clicked = ChoiceRow("##storms", T(TKEY("strong_nights"), "Strong Nights"),
				{ T(TKEY("storms_rare"), "Rare"), T(TKEY("storms_occasional"), "Occasional"), T(TKEY("storms_frequent"), "Frequent"), T(TKEY("custom"), "Custom") },
				storms, T(TKEY("strong_nights_tooltip"), "How often a strong, bright show happens. Needs New Each Night."));
			if (clicked >= 0) {
				customStorms = clicked == kCustom;
				if (clicked < kCustom)
					settings.GreatStormChance = kStormChance[clicked];
				storms = clicked;
			}
		}
		if (scenePage || storms == kCustom) {
			ImGui::Indent();
			Util::PercentageSlider(T(TKEY("great_storm_chance"), "Strong Night Chance"), &settings.GreatStormChance, 0.0f, 100.0f, "%.0f %%", ImGuiSliderFlags_AlwaysClamp);
			ImGui::Unindent();
		}
	}

	// Corona
	if (!scenePage) {
		const int clicked = ChoiceRow("##corona", T(TKEY("corona"), "Corona"),
			{ T(TKEY("corona_off"), "Off"), T(TKEY("corona_strong_nights"), "Strong Nights"), T(TKEY("corona_every_night"), "Every Night") },
			std::clamp(settings.CoronaMode, 0, 2), T(TKEY("corona_tooltip"), "The burst of rays straight overhead. With New Each Night off, every night counts as a strong night."));
		if (clicked >= 0)
			settings.CoronaMode = clicked;
	}

	ImGui::Spacing();
	if (ImGui::CollapsingHeader(T(TKEY("section_more"), "More Settings"))) {
		ImGui::SliderInt(T(TKEY("curtain_count"), "Curtain Count"), &settings.CurtainCount, 1, kMaxCurtains, "%d", ImGuiSliderFlags_AlwaysClamp);
		Util::HoverTip(T(TKEY("curtain_count_tooltip"), "How many curtains fill the sky. The faint ones near the horizon go first."));
		ImGui::SliderFloat(T(TKEY("haze"), "Sky Glow"), &settings.Haze, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		Util::HoverTip(T(TKEY("haze_tooltip"), "A soft glow around the curtains."));
		ImGui::SliderFloat(T(TKEY("nebula"), "Top Glow"), &settings.Nebula, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		Util::HoverTip(T(TKEY("nebula_tooltip"), "A glow in the top color above the curtains."));
		ImGui::SliderFloat(T(TKEY("corona_strength"), "Corona Strength"), &settings.CoronaStrength, 0.0f, 2.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		Util::HoverTip(T(TKEY("corona_strength_tooltip"), "How bright the corona glows."));
		ImGui::Checkbox(T(TKEY("new_pattern_each_night"), "New Each Night"), &settings.NewPatternEachNight);
		Util::HoverTip(T(TKEY("new_pattern_each_night_tooltip"), "Each night gets its own shape and strength. Off keeps the same aurora every night."));

		if (!scenePage && ImGui::TreeNodeEx(T(TKEY("disabled_worldspaces"), "Disabled Worldspaces"), ImGuiTreeNodeFlags_None)) {
			Util::TextUnformattedDisabled(T(TKEY("disabled_worldspaces_hint"), "No aurora here, so realms like Sovngarde keep their own sky."));
			if (Util::WorldspaceListEditor(settings.DisabledWorldspaces))
				PublishDisabledWorldspaces();
			ImGui::TreePop();
		}
	}
}

void ProceduralAurora::DrawDebugSection()
{
	if (SceneWidgetInterceptor::IsArmed())
		return;

	Util::DebugSection section;
	if (!section)
		return;

	const auto night = GetNight();
	ImGui::Text(T(TKEY("debug_night"), "Night: %u"), GetNightIndex());
	ImGui::Text(T(TKEY("debug_storm"), "Storm: %.2f"), night.storm);
	ImGui::Text(T(TKEY("debug_corona"), "Corona: %.2f"), GetCoronaAmount(night.storm));
	ImGui::Text(T(TKEY("debug_visibility"), "Visibility: %.2f (vanilla %.2f)"), auroraVisibility, vanillaVisibility.load(std::memory_order_relaxed));
	ImGui::Text(T(TKEY("debug_curtains"), "Curtains: %.2f"), curtainCount);
	ImGui::Text(T(TKEY("debug_time"), "Animation Time: %.1f"), animationTime);
}

bool ProceduralAurora::IsWorldspaceDisabled(const RE::TESWorldSpace* worldspace) const
{
	return Util::IsWorldspaceListed(gameDisabledWorldspaces, worldspace);
}

void ProceduralAurora::PublishDisabledWorldspaces()
{
	GameThread::Write(GameWrite::kAuroraWorldspaces, [this, list = settings.DisabledWorldspaces]() mutable {
		gameDisabledWorldspaces = std::move(list);
		realmListChanged = true;
	});
}

ProceduralAurora::CommonBufferData ProceduralAurora::GetCommonBufferData()
{
	// The feature buffer is packed several times a frame. Every pack of a frame gets the block its first one made, so the
	// animation clock advances once a frame.
	static std::uint64_t packedFrame = UINT64_MAX;
	static CommonBufferData packed{};
	const auto frame = RenderGraph::FrameClock::BeginFrame();
	if (packedFrame != frame) {
		packedFrame = frame;
		packed = PackCommonBufferData();
	}
	return packed;
}

ProceduralAurora::CommonBufferData ProceduralAurora::PackCommonBufferData()
{
	const Block* frame = Snapshot::CurrentBlock<Block>();
	if (!IsActive() || (frame && frame->inOtherRealm)) {
		previewing = false;
		auroraVisibility = 0.0f;
		lastClockUpdate = {};
		lastGameDays = -1.0;
		return {};
	}

	const auto night = GetNight();
	CommonBufferData data{};
	// The middle and lower edge colors go to the shader as OKLCh, the lower hue unwrapped relative to the middle one so
	// the shader can blend them. Colors used as they are go in display space, so each pixel skips the conversion.
	const auto middle = ToAuroraLch(night.body);
	auto lower = ToAuroraLch(night.fringe);
	lower[2] = RouteHue(middle[2], lower[2]);
	const auto middleDisplay = LchToDisplay(middle);
	const auto topDisplay = LchToDisplay(ToAuroraLch(night.crown));
	data.FringeColor = float4{ lower[0], lower[1], lower[2], night.fringeAmount };
	data.BodyColor = float4{ middle[0], middle[1], middle[2], night.storm };
	data.CrownColor = float4{ topDisplay[0], topDisplay[1], topDisplay[2], night.crownStart };
	data.BodyDisplayColor = float3{ middleDisplay[0], middleDisplay[1], middleDisplay[2] };
	data.Brightness = settings.Brightness;

	// Advance the animation clock by real time, paused while the game is paused; it restarts each in-game night
	const auto now = std::chrono::steady_clock::now();
	const bool firstFrame = lastClockUpdate.time_since_epoch().count() == 0;
	double delta = firstFrame ? 0.0 : std::chrono::duration<double>(now - lastClockUpdate).count();
	lastClockUpdate = now;
	// Fades follow real time, also while the game is paused, so the menu and preview respond
	const float fadeStep = static_cast<float>(std::clamp(delta, 0.0, 0.1));
	const float targetCurtains = static_cast<float>(std::clamp(settings.CurtainCount, 1, kMaxCurtains));
	curtainCount = firstFrame ? targetCurtains : curtainCount + std::clamp(targetCurtains - curtainCount, -fadeStep, fadeStep);
	const auto& snapshot = Snapshot::Current();
	if (snapshot && snapshot->menus.paused)
		delta = 0.0;
	const uint32_t nightIndex = GetNightIndex();
	if (nightIndex != clockNight) {
		clockNight = nightIndex;
		animationTime = 0.0;
	}
	animationTime += std::clamp(delta, 0.0, 0.1) * settings.Speed * std::lerp(0.7, 1.3, static_cast<double>(night.storm));
	data.Time = static_cast<float>(animationTime);
	data.Softness = settings.Softness;
	// Ease toward the vanilla visibility so the aurora never pops; snap on the first frame and after time jumps
	float vanilla = frame ? frame->vanillaVisibility : 0.0f;
	if (!std::isfinite(vanilla) || vanilla < kMinVisibility)
		vanilla = 0.0f;
	if (previewing && std::chrono::duration<double>(now - lastMenuDraw).count() > 0.5)
		previewing = false;
	if (previewing)
		vanilla = 1.0f;
	const double gameDays = snapshot ? static_cast<double>(snapshot->gameDaysPassed) : -1.0;
	const bool timeJumped = lastGameDays >= 0.0 && gameDays >= 0.0 && std::abs(gameDays - lastGameDays) > kTimeJumpDays;
	lastGameDays = gameDays;
	const float visibilityStep = fadeStep * 0.5f;
	auroraVisibility = (firstFrame || timeJumped || !std::isfinite(auroraVisibility)) ?
	                       vanilla :
	                       auroraVisibility + std::clamp(vanilla - auroraVisibility, -visibilityStep, visibilityStep);
	// The cut-off applies only to what the shader gets, so small steps at high frame rates still add up
	data.Atmosphere = float3{ auroraVisibility < kMinVisibility ? 0.0f : auroraVisibility, settings.Haze, settings.Nebula };
	data.CurtainSize = std::clamp(settings.CurtainSize, 0.5f, 1.5f);
	data.CurtainCount = curtainCount;
	data.RayStrength = settings.RayStrength;
	data.CoronaAmount = GetCoronaAmount(night.storm);
	data.Enabled = 1;

	// One seed per night: the day count rounds over at noon, so a night keeps its pattern past midnight
	float seed = 0.0f;
	if (settings.NewPatternEachNight)
		seed = std::fmod(static_cast<float>(nightIndex) * 0.618034f, 1.0f) * 97.0f;
	data.Seed = seed;

	// Motion that is the same for every pixel, so the shader doesn't work it out per pixel
	const float t = data.Time;
	const float cseed = Frac(seed * 0.0713f) * 64.0f;
	const float surge = SmoothStep(std::lerp(0.75f, 0.55f, night.storm), std::lerp(0.95f, 0.8f, night.storm), Noise(cseed + 21.0f, t * 0.004f));
	constexpr float kArcSeeds[kMaxCurtains] = { 0.0f, 1.0f, 2.0f, 3.0f, 4.0f, 6.0f, 7.0f };  // ribbons, then distant arcs
	for (int j = 0; j < kMaxCurtains; j++) {
		const float waveSeed = Frac(seed * 0.0713f + kArcSeeds[j] * 0.317f) * 64.0f;
		data.RibbonMotion[j] = float4{
			(Noise(waveSeed, t * 0.02f) - 0.5f) * 0.25f,
			1.0f + 0.06f * (Noise(waveSeed + 5.0f, t * 0.015f) * 2.0f - 1.0f),
			std::lerp(0.8f, 1.2f, Noise(waveSeed + 9.0f, t * 0.05f)),
			t * 0.03f * (Hash11(waveSeed) > 0.5f ? 1.0f : -1.0f)
		};
	}
	data.CoronaMotion = float4{
		Noise(cseed + 2.0f, t * 0.01f) - 0.5f,
		Noise(cseed + 4.0f, t * 0.01f) - 0.5f,
		1.0f + 0.18f * (Noise(cseed + 11.0f, t * 0.03f) * 2.0f - 1.0f) + 0.25f * surge,
		(Noise(cseed + 13.0f, t * 0.025f) - 0.5f) * 0.2f
	};
	data.SkyMotion = float4{ surge, Hash11(cseed + 17.0f) * 6.2832f + (Noise(cseed + 19.0f, t * 0.01f) - 0.5f) * 2.0f, 0.85f + 0.15f * Noise(cseed + 9.0f, t * 0.05f), 0.0f };
	return data;
}

uint32_t ProceduralAurora::GetNightIndex()
{
	const auto& snapshot = Snapshot::Current();
	if (!snapshot)
		return 0;
	return static_cast<uint32_t>(std::max(std::floor(snapshot->gameDaysPassed + 0.5f), 0.0f));
}

void ProceduralAurora::PostPostLoad()
{
	Snapshot::RegisterCapture(&ProceduralAurora::Capture);
}

void ProceduralAurora::Capture(Snapshot::Builder& a_builder)
{
	const auto& aurora = globals::features::proceduralAurora;
	if (!aurora.loaded)
		return;
	a_builder.Set(Block{ .vanillaVisibility = aurora.vanillaVisibility.load(std::memory_order_relaxed), .inOtherRealm = aurora.inOtherRealm });
}

void ProceduralAurora::OnSkyUpdate(RE::Sky* a_sky)
{
	ZoneScoped;
	const auto player = CS_ENGINE_READ(Player, CapturePoint, RE::PlayerCharacter::GetSingleton());
	const auto worldspace = player ? player->GetWorldspace() : nullptr;
	if (worldspace != lastWorldspace || std::exchange(realmListChanged, false)) {
		lastWorldspace = worldspace;
		worldspaceDisabled = IsWorldspaceDisabled(worldspace);
	}
	// Always-visible aurora models are scripted skies (eclipse, Bloodmoon, realm vortexes), so they keep their own art
	const auto weather = a_sky ? a_sky->currentWeather : nullptr;
	const bool specialSky = weather && weather->data.flags.any(RE::TESWeather::WeatherDataFlag::kPermAurora);
	inOtherRealm = worldspaceDisabled || specialSky;
	const bool hideRibbons = IsActive() && !inOtherRealm;
	if (!hideRibbons && !ribbonsCulled)
		return;

	// The game fades its aurora in and out through the material alpha of its ribbons; culling them leaves that alpha
	// untouched, so it can still be read while the ribbons are hidden.
	float visibility = 0.0f;
	const auto root = a_sky ? a_sky->auroraRoot.get() : nullptr;
	if (root) {
		const bool showing = a_sky->mode.get() == RE::Sky::Mode::kFull && !root->GetAppCulled();
		RE::BSVisit::TraverseScenegraphGeometries(root, [&](RE::BSGeometry* a_geometry) {
			if (IsVanillaAuroraRibbon(a_geometry->name.c_str())) {
				a_geometry->SetAppCulled(hideRibbons);
				if (showing) {
					if (auto effect = netimmerse_cast<RE::BSEffectShaderProperty*>(a_geometry->GetGeometryRuntimeData().shaderProperty.get()))
						visibility = std::max(visibility, effect->QMaterialAlpha());
				}
			}
			return RE::BSVisit::BSVisitControl::kContinue;
		});
	}
	ribbonsCulled = hideRibbons;
	vanillaVisibility.store(std::clamp(visibility, 0.0f, 1.0f), std::memory_order_relaxed);
}

ProceduralAurora::Night ProceduralAurora::GetNight() const
{
	Night night;
	night.fringe = settings.FringeColor;
	night.body = settings.BodyColor;
	night.crown = settings.CrownColor;
	night.fringeAmount = settings.FringeAmount;
	night.crownStart = settings.CrownStart;

	if (!Snapshot::Current())
		return night;
	const uint32_t nightIndex = GetNightIndex();
	auto roll = [nightIndex](uint32_t salt) { return Util::Random01(nightIndex, salt); };

	if (settings.NewPatternEachNight)
		night.storm = roll(1) < settings.GreatStormChance ? 0.85f + 0.15f * roll(2) : 0.3f + 0.45f * roll(2);

	if (settings.SurpriseColors) {
		const auto index = static_cast<size_t>(roll(4) * static_cast<float>(kColorPresets.size())) % kColorPresets.size();
		const auto& preset = kColorPresets[index];
		night.fringe = preset.fringe;
		night.body = preset.body;
		night.crown = preset.crown;
		night.fringeAmount = preset.fringeAmount;
		night.crownStart = preset.crownStart;
		night.colorPreset = static_cast<int>(index);
	}
	return night;
}

void ProceduralAurora::LoadSettings(json& o_json)
{
	settings = o_json;

	// Keep hand-edited values inside the slider ranges; a non-finite value (NaN, inf) falls back to its default
	const Settings defaults{};
	auto sanitize = [](float& value, float fallback, float minValue, float maxValue) {
		value = std::isfinite(value) ? std::clamp(value, minValue, maxValue) : fallback;
	};
	auto& s = settings;
	sanitize(s.Brightness, defaults.Brightness, 0.0f, 3.0f);
	sanitize(s.Speed, defaults.Speed, 0.0f, 2.0f);
	sanitize(s.RayStrength, defaults.RayStrength, 0.0f, 2.0f);
	sanitize(s.Softness, defaults.Softness, 0.0f, 1.0f);
	sanitize(s.Haze, defaults.Haze, 0.0f, 1.0f);
	sanitize(s.Nebula, defaults.Nebula, 0.0f, 1.0f);
	sanitize(s.FringeAmount, defaults.FringeAmount, 0.0f, 1.0f);
	sanitize(s.CrownStart, defaults.CrownStart, 0.0f, 1.0f);
	sanitize(s.GreatStormChance, defaults.GreatStormChance, 0.0f, 1.0f);
	sanitize(s.CoronaStrength, defaults.CoronaStrength, 0.0f, 2.0f);
	s.CoronaMode = std::clamp(s.CoronaMode, 0, 2);
	sanitize(s.CurtainSize, defaults.CurtainSize, 0.5f, 1.5f);
	s.CurtainCount = std::clamp(s.CurtainCount, 1, kMaxCurtains);
	const std::array colors{ std::pair{ &s.FringeColor, &defaults.FringeColor }, std::pair{ &s.BodyColor, &defaults.BodyColor }, std::pair{ &s.CrownColor, &defaults.CrownColor } };
	for (const auto& [color, fallback] : colors)
		for (size_t i = 0; i < color->size(); ++i)
			sanitize((*color)[i], (*fallback)[i], 0.0f, 1.0f);
	PublishDisabledWorldspaces();
}

void ProceduralAurora::SaveSettings(json& o_json)
{
	o_json = settings;
}

void ProceduralAurora::RestoreDefaultSettings()
{
	settings = {};
	PublishDisabledWorldspaces();
	customColors = customMotion = customDetail = customStorms = false;
}

#undef I18N_KEY_PREFIX
