#include "NewFeature.h"

#include "NewFeature/ORGNewFeature.h"

#include "Diagnostics/Capture/Helpers.h"
#include "I18n/I18n.h"

#define I18N_KEY_PREFIX "feature.new_feature."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	NewFeature::Settings,
	Enabled,
	Saturation)

namespace
{
	constexpr float kMaxSaturation = 2.0f;
}

NewFeature::NewFeature()
{
	settings.Enabled.Bind(CS::SettingRegistry::Declare("NewFeature.Enabled"));
	settings.Saturation.Bind(CS::SettingRegistry::Declare("NewFeature.Saturation"));
}

void NewFeature::RestoreDefaultSettings()
{
	settings = {};
}

void NewFeature::LoadSettings(json& o_json)
{
	settings = o_json;
	// A settings file can hold anything, so clamp it before a frame uses it.
	settings.Saturation = std::clamp<float>(settings.Saturation, 0.0f, kMaxSaturation);
}

void NewFeature::SaveSettings(json& o_json)
{
	o_json = settings;
}

void NewFeature::DrawSettings()
{
	Util::Checkbox(T(TKEY("enabled"), "Enabled"), settings.Enabled);
	Util::SliderFloat(T(TKEY("saturation"), "Saturation"), settings.Saturation, 0.0f, kMaxSaturation, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("saturation_tooltip"), "0 is grey, 1 leaves the colours as they are."));
	}
}

void NewFeature::SetupResources()
{
	ORGNewFeature::Get().Setup();
}

void NewFeature::PostPostLoad()
{
	// The capture's zip gets start/new-feature.json and end/new-feature.json.
	Diagnostics::Capture::RegisterSnapshot("new-feature.json", Diagnostics::Capture::Thread::Render, Diagnostics::Capture::Moment::StartAndEnd,
		[](std::string_view) { return globals::features::newFeature.DescribeState(); });
}

std::string NewFeature::DescribeState() const
{
	// What the frame runs with, which can differ from the menu's value until a frame revision carries it.
	json j;
	j["enabledThisFrame"] = settings.Enabled.Adopted();
	j["saturation"] = settings.Saturation.Adopted();
	j["onGraph"] = ORGNewFeature::Get().IsActive();
	return j.dump(1);
}

#undef I18N_KEY_PREFIX
