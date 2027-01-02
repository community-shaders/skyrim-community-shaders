#include "CODBloom.h"

#include "Features/PostProcessing.h"
#include "I18n/I18n.h"
#include "Menu/MenuIcons.h"
#include "State.h"
#include "Util.h"
#include "Utils/DebugView.h"

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	CODBloom::Settings,
	Threshold,
	UpsampleRadius,
	BlendFactor,
	MipBlendFactor)

CODBloom::CODBloom()
{
	CS_BIND_SETTINGS("PostProcessing.CODBloom", settings, MipBlendFactor);
}

void CODBloom::DrawSettings()
{
	ImGui::SliderFloat(T("feature.post_processing.codbloom.threshold", "Threshold"), &settings.Threshold, -7.f, 23.f, "%+.2f EV100");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.codbloom.threshold_hint", "Scene luminance threshold before exposure, using the Physical Sky / Linear Lighting unit scale. EV100 = log2(luminance in cd/m2) + 3 (K = 12.5); 0 EV100 = 0.125 cd/m2."));
	ImGui::SliderFloat(T("feature.post_processing.codbloom.upsampling_radius", "Upsampling Radius"), &settings.UpsampleRadius, 1.f, 5.f, "%.1f px");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.codbloom.a_greater_radius_makes_the_bloom_slightly_blurrier", "A greater radius makes the bloom slightly blurrier."));

	ImGui::SliderFloat(T("feature.post_processing.codbloom.mix", "Mix"), &settings.BlendFactor, 0.f, 1.f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.codbloom.mix_tooltip", "How much bloom is blended over the image."));

	ImGui::SeparatorText(T("feature.post_processing.codbloom.section_levels", "Bloom Levels"));
	Util::SettingHint(T("feature.post_processing.codbloom.levels_hint", "Pick a level, then set its intensity. Higher levels control wider, softer bloom."), false);

	static int mipLevel = 1;
	ImGui::SliderInt(T("feature.post_processing.codbloom.mip_level", "Mip Level"), &mipLevel, 1, (int)settings.MipBlendFactor.size(), "%d", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.codbloom.the_greater_the_level_the_blurrier_the_part", "The greater the level, the blurrier the part it controls"));
	// The factors are one setting, so an edit sets the whole array.
	Util::SliderFloat(T("feature.post_processing.codbloom.intensity", "Intensity"), settings.MipBlendFactor[mipLevel - 1], 0.f, 1.f, "%.2f");
}

void CODBloom::RestoreDefaultSettings()
{
	settings = {};
}

void CODBloom::LoadSettings(json& o_json)
{
	settings = o_json;
}

void CODBloom::SaveSettings(json& o_json)
{
	o_json = settings;
}

CODBloom::BloomCB CODBloom::Constants(int a_mip, int a_usedMips) const
{
	BloomCB data = {
		.Threshold = exp2(settings.Threshold - 3.0f),
		.UpsampleRadius = settings.UpsampleRadius,
		.UpsampleMult = 1.f,
		.CurrentMipMult = 1.f
	};
	if (a_mip >= 1) {
		if (a_mip == a_usedMips - 2)
			data.UpsampleMult = settings.MipBlendFactor[a_mip];
		data.CurrentMipMult = settings.MipBlendFactor[a_mip - 1];
	}
	return data;
}

int CODBloom::UsedMipsFor(const std::array<float, s_BloomMips - 1>& a_factors)
{
	return static_cast<int>(a_factors[s_BloomMips - 2] == 0.f && a_factors[s_BloomMips - 3] == 1.f ? s_BloomMips - 1 : s_BloomMips);
}
