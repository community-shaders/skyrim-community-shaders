#include "WindFeature.h"

#include "Wind.h"

#define I18N_KEY_PREFIX "feature.wind."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	WindFeature::Settings,
	GustFrequency)

void WindFeature::DrawSettings()
{
	{
		const auto& wind = Wind::Get();
		const float angleDeg = wind.angle * 57.29578f;
		ImGui::Text("%s", std::vformat(T(TKEY("status"), "Shared wind: angle {:.0f} deg   speed {:.2f}   storminess {:.2f}   gust {:.2f}"),
							  std::make_format_args(angleDeg, wind.speed, wind.storminess, wind.gust))
							  .c_str());
	}

	if (ImGui::SliderFloat(T(TKEY("gust_frequency"), "Gust Frequency"), &settings.GustFrequency, 0.25f, 4.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp))
		ApplySettings();
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("gust_frequency_tooltip"), "How often gusts come, for everything that uses the shared wind. 1 = a chance of a gust about every 14 seconds; 2 = twice as often."));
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

void WindFeature::ApplySettings()
{
	settings.GustFrequency = std::clamp(settings.GustFrequency, 0.25f, 4.0f);
	Wind::SetGustTuning({ settings.GustFrequency });
}
