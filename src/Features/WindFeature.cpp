#include "WindFeature.h"

#include "Utils/Zones.h"
#include "Snapshot/Publication.h"
#include "Wind.h"

#define I18N_KEY_PREFIX "feature.wind."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	WindFeature::Settings,
	Enabled,
	GustFrequency,
	PrecipitationGust,
	Shifts,
	Turbulence,
	TurnChance,
	MaxAngle,
	SnapMix,
	Lulls,
	Smoothing)

void WindFeature::DrawSettings()
{
	{
		const auto& wind = Wind::Get();
		const float angleDeg = wind.angle * 57.29578f;
		ImGui::Text("%s", std::vformat(T(TKEY("status"), "Shared wind: angle {:.0f} deg   speed {:.2f}   storminess {:.2f}   gust {:.2f}"),
							  std::make_format_args(angleDeg, wind.speed, wind.storminess, wind.gust))
							  .c_str());
		const float shiftDeg = wind.rawAngleOffset * 57.29578f;
		ImGui::Text("%s", std::vformat(T(TKEY("shift_status"), "Storm shift: {:+.0f} deg   speed x{:.2f}   turn {:.2f}"),
							  std::make_format_args(shiftDeg, wind.rawSpeedScale, wind.turn))
							  .c_str());
	}

	if (ImGui::Checkbox(T(TKEY("enabled"), "Enabled"), &settings.Enabled))
		ApplySettings();
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("enabled_tooltip"), "Turns on the gust frequency, storm wind shifts and snow and rain gusts below. Off, gusts come at the default rate, the wind does not shift, and snow and rain follow the game's own wind."));
	}

	Util::DisableGuard disabled(!settings.Enabled);
	if (ImGui::SliderFloat(T(TKEY("gust_frequency"), "Gust Frequency"), &settings.GustFrequency, 0.25f, 4.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp))
		ApplySettings();
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("gust_frequency_tooltip"), "How often gusts come, for everything that uses the shared wind. 1 = a chance of a gust about every 14 seconds; 2 = twice as often."));
	}

	ImGui::SeparatorText(T(TKEY("shifts"), "Storm Wind Shifts"));
	bool changed = ImGui::Checkbox(T(TKEY("shifts_enable"), "Wind Shifts"), &settings.Shifts);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("shifts_enable_tooltip"), "In rain and windy snow the wind wanders, turns during some gusts and briefly drops. Calm and cloudy weather never shift. Snow, rain, grass and trees follow; the game's own wind is not changed."));
	}
	ImGui::BeginDisabled(!settings.Shifts);
	changed |= ImGui::SliderFloat(T(TKEY("turbulence"), "Turbulence"), &settings.Turbulence, 0.0f, 2.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("turbulence_tooltip"), "Constant wander of the wind direction and speed in storms. 1 = about 20 degrees either side in a blizzard. 0 = off."));
	}
	changed |= ImGui::SliderFloat(T(TKEY("turn_chance"), "Turn Chance"), &settings.TurnChance, 0.0f, 2.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("turn_chance_tooltip"), "How often a gust turns the wind. 1 = a quarter of storm rain gusts and half of snowstorm gusts. 0 = no turns."));
	}
	changed |= ImGui::SliderFloat(T(TKEY("max_angle"), "Max Turn Angle"), &settings.MaxAngle, 0.0f, 150.0f, "%.0f deg", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("max_angle_tooltip"), "The largest turn a gust makes. Each turn is between about half this and this."));
	}
	changed |= ImGui::SliderFloat(T(TKEY("snap_mix"), "Snap Mix"), &settings.SnapMix, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("snap_mix_tooltip"), "Share of turns that snap (about half a second) instead of ramping (a few seconds). 0 = always smooth, 1 = always snap."));
	}
	changed |= ImGui::SliderFloat(T(TKEY("lulls"), "Lulls"), &settings.Lulls, 0.0f, 2.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("lulls_tooltip"), "How often the storm wind briefly drops, so snow falls more steeply for a moment. 0 = no lulls."));
	}
	changed |= ImGui::SliderFloat(T(TKEY("smoothing"), "Foliage Lag"), &settings.Smoothing, 0.2f, 4.0f, "%.1f s", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("smoothing_tooltip"), "How far grass and trees lag behind a shift. Snow and rain follow at once."));
	}
	ImGui::EndDisabled();
	if (changed)
		ApplySettings();

	ImGui::SeparatorText(T(TKEY("precipitation"), "Snow and Rain"));
	ImGui::SliderFloat(T(TKEY("precipitation_gust"), "Precipitation Gust"), &settings.PrecipitationGust, 0.0f, 4.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("precipitation_gust_tooltip"), "Snow and rain are pushed along the wind during a gust, so they surge with the grass. Still snowfall and windless rain are not pushed. 0 = off. Not in VR yet."));
	}
}

void WindFeature::SaveSettings(json& o_json)
{
	o_json = settings;
}

void WindFeature::LoadSettings(json& o_json)
{
	settings = o_json;
	ApplySettings();
}

void WindFeature::RestoreDefaultSettings()
{
	settings = {};
	ApplySettings();
}

float WindFeature::GetPrecipitationGust() const
{
	return loaded && settings.Enabled ? std::clamp(settings.PrecipitationGust, 0.0f, 4.0f) : 0.0f;
}

float2 WindFeature::StepPrecipitationDrift(bool a_rain, const RE::NiPoint3& a_windVelocity)
{
	constexpr double kPrecipGustSpeed = 1500.0;  // world units per second at a full gust and setting 1
	auto& drift = drifts[a_rain ? 1 : 0];
	Wind::Update();
	// The pause-aware clock, so snow and rain stop in menus, the console and the map like the engine's own. It moves on every
	// render, also between two game updates.
	const double now = Wind::GetSeconds();
	if (now != drift.time) {
		const double dt = drift.time < 0.0 ? 0.0 : std::clamp(now - drift.time, 0.0, 0.1);
		drift.time = now;
		const auto& wind = Wind::Get();
		// Shift: the engine's own horizontal wind for this emitter, turned by the shift angle and scaled by the
		// shift speed, minus the engine's wind. With no shift this is zero.
		double vx = 0.0, vy = 0.0;
		if (ShiftsActive()) {
			const double wx = a_windVelocity.x, wy = a_windVelocity.y;
			const double c = std::cos(wind.rawAngleOffset), sn = std::sin(wind.rawAngleOffset);
			const double scale = wind.rawSpeedScale;
			vx = (wx * c - wy * sn) * scale - wx;
			vy = (wx * sn + wy * c) * scale - wy;
		}
		// Gated by the weather's wind speed, so still snow and windless drizzle stay calm: snow fades in from
		// 0.3 to 0.6 (the shifts' snow gate), rain from a lower 0.1 to 0.3 (rain is pushed in moderate wind too).
		const double lo = a_rain ? 0.1 : 0.3, hi = a_rain ? 0.3 : 0.6;
		const double t = std::clamp((wind.baseSpeed - lo) / (hi - lo), 0.0, 1.0);
		const double gate = t * t * (3.0 - 2.0 * t);
		const double push = GetPrecipitationGust() * gate * std::clamp(Wind::GetCameraGust(), 0.0f, 1.0f) * kPrecipGustSpeed;
		vx += wind.rawDirection.x * push;
		vy += wind.rawDirection.y * push;
		if (!std::isfinite(vx) || !std::isfinite(vy) || !PrecipitationActive())
			vx = vy = 0.0;  // with both settings off, keep the built-up offset but add nothing to it
		else
			hasDrift = true;
		drift.velocity = float2{ static_cast<float>(vx), static_cast<float>(vy) };
		// Kept unwrapped: two emitters of a type (outgoing and incoming weather) can share it with different cube sizes.
		drift.total[0] += vx * dt;
		drift.total[1] += vy * dt;
	}
	return drift.velocity;
}

void WindFeature::DriftPrecipitation(bool a_rain, const RE::NiPoint3& a_windVelocity, float a_cubeSize, RE::NiPoint3& a_compositeOffset, RE::NiPoint3& a_frameVelocity)
{
	DCLF_ZONE("CS.Wind.DriftPrecipitation");
	// Seconds of the drift's movement a streak shows
	constexpr float kStreakSeconds = 1.0f / 60.0f;
	const float2 velocity = StepPrecipitationDrift(a_rain, a_windVelocity);
	const auto& drift = drifts[a_rain ? 1 : 0];
	// The shader wraps each axis with a signed fmod over the cube size, so the added offset must keep the sign of the
	// engine's offset on that axis. Shifting by whole cubes is invisible.
	const double cubeSize = std::max(static_cast<double>(a_cubeSize), 1.0);
	const auto wrapped = [cubeSize](double a_extra, float a_engine) {
		double e = std::fmod(a_extra, cubeSize);
		if (e < 0.0)
			e += cubeSize;
		return static_cast<float>(a_engine < 0.0f ? e - cubeSize : e);
	};
	a_compositeOffset.x += wrapped(drift.total[0], a_compositeOffset.x);
	a_compositeOffset.y += wrapped(drift.total[1], a_compositeOffset.y);
	a_frameVelocity.x += velocity.x * kStreakSeconds;
	a_frameVelocity.y += velocity.y * kStreakSeconds;
}

void WindFeature::ApplySettings()
{
	// Clamp in place so loaded values match the slider ranges the panel shows.
	settings.GustFrequency = std::clamp(settings.GustFrequency, 0.25f, 4.0f);
	settings.PrecipitationGust = std::clamp(settings.PrecipitationGust, 0.0f, 4.0f);
	settings.Turbulence = std::clamp(settings.Turbulence, 0.0f, 2.0f);
	settings.TurnChance = std::clamp(settings.TurnChance, 0.0f, 2.0f);
	settings.MaxAngle = std::clamp(settings.MaxAngle, 0.0f, 150.0f);
	settings.SnapMix = std::clamp(settings.SnapMix, 0.0f, 1.0f);
	settings.Lulls = std::clamp(settings.Lulls, 0.0f, 2.0f);
	settings.Smoothing = std::clamp(settings.Smoothing, 0.2f, 4.0f);
	Wind::SetGustTuning({ settings.Enabled ? settings.GustFrequency : Wind::GustTuning{}.frequency });
	Wind::SetShiftTuning({ .enabled = settings.Enabled && settings.Shifts,
		.turbulence = settings.Turbulence,
		.turnChance = settings.TurnChance,
		.maxAngle = settings.MaxAngle,
		.snapMix = settings.SnapMix,
		.lulls = settings.Lulls,
		.smoothing = settings.Smoothing });
}
