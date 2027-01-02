#include "LocalExposure.h"

#include "Features/PostProcessing.h"
#include "HistogramAutoExposure.h"
#include "I18n/I18n.h"
#include "Menu/MenuIcons.h"
#include "State.h"
#include "Util.h"
#include "Utils/DebugView.h"

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	LocalExposure::Settings,
	Exposure,
	Strength,
	HighlightContrast,
	ShadowContrast,
	DetailStrength,
	BaseBlend,
	BlurredLuminanceKernelSize,
	MiddleGreyBias,
	HighlightThreshold,
	ShadowThreshold,
	HighlightThresholdStrength,
	ShadowThresholdStrength)

void LocalExposure::DrawSettings()
{
	auto* exposure = owner ? owner->GetPipelineFeature<HistogramAutoExposure>(PostProcessing::FeaturePipelineIndex::AutoExposure) : nullptr;
	ImGui::SeparatorText(T("feature.post_processing.local_exposure.section_tone", "Tone"));
	if (!exposure || !exposure->IsActive()) {
		ImGui::SliderFloat(T("feature.post_processing.local_exposure.exposure", "Exposure"), &settings.Exposure, 0.f, 4.f, "%.2f");
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T("feature.post_processing.local_exposure.manual_brightness_normalization_used_when_histogram_auto_exposure", "Manual brightness normalization used when Histogram Auto Exposure is disabled. Higher values make the scene behave brighter."));
	} else {
		Util::SettingHint(T("feature.post_processing.local_exposure.exposure_from_auto_exposure", "Brightness follows Histogram Auto Exposure."), false);
	}

	ImGui::SliderFloat(T("feature.post_processing.local_exposure.strength", "Strength"), &settings.Strength, 0.f, 1.f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.local_exposure.strength_tooltip", "Blends the local adjustment with the globally exposed image."));

	ImGui::SliderFloat(T("feature.post_processing.local_exposure.highlight_contrast", "Highlight Contrast"), &settings.HighlightContrast, 0.f, 1.f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.local_exposure.highlight_contrast_tooltip", "Controls base-layer contrast above middle grey. Lower values recover more highlight range."));

	ImGui::SliderFloat(T("feature.post_processing.local_exposure.shadow_contrast", "Shadow Contrast"), &settings.ShadowContrast, 0.f, 1.f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.local_exposure.shadow_contrast_tooltip", "Controls base-layer contrast below middle grey. Lower values lift shadows more strongly."));

	ImGui::SliderFloat(T("feature.post_processing.local_exposure.detail_strength", "Detail Strength"), &settings.DetailStrength, 0.f, 2.f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.local_exposure.detail_strength_tooltip", "Preserves or boosts fine luminance detail separated from the base layer. 1.0 keeps the original detail contrast."));

	ImGui::SeparatorText(T("feature.post_processing.local_exposure.section_halos", "Halo Control"));
	ImGui::SliderFloat(T("feature.post_processing.local_exposure.base_blend", "Soft Base Blend"), &settings.BaseBlend, 0.f, 1.f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.local_exposure.base_blend_tooltip", "Blends the edge-aware base with a broad smooth base. Higher values reduce halos and keep large highlights natural."));

	ImGui::SliderFloat(T("feature.post_processing.local_exposure.blurred_luminance_kernel_size", "Blurred Luminance Kernel Size"), &settings.BlurredLuminanceKernelSize, 0.f, 100.f, "%.1f%%", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.local_exposure.blurred_luminance_kernel_size_tooltip", "Sets the broad luminance blur diameter as a percentage of screen width."));

	ImGui::SeparatorText(T("feature.post_processing.local_exposure.advanced", "Advanced"));
	ImGui::SliderFloat(T("feature.post_processing.local_exposure.middle_grey_bias", "Middle Grey Bias"), &settings.MiddleGreyBias, -4.f, 4.f, "%+.2f EV");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.local_exposure.middle_grey_bias_tooltip", "Moves the tonal pivot used to separate highlight and shadow adjustments."));

	ImGui::SliderFloat(T("feature.post_processing.local_exposure.highlight_threshold", "Highlight Threshold"), &settings.HighlightThreshold, 0.f, 4.f, "%.2f EV");
	ImGui::SliderFloat(T("feature.post_processing.local_exposure.highlight_threshold_strength", "Highlight Threshold Strength"), &settings.HighlightThresholdStrength, 0.f, 1.f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.local_exposure.highlight_threshold_tooltip", "Protects tones near middle grey before highlight compression begins."));

	ImGui::SliderFloat(T("feature.post_processing.local_exposure.shadow_threshold", "Shadow Threshold"), &settings.ShadowThreshold, 0.f, 4.f, "%.2f EV");
	ImGui::SliderFloat(T("feature.post_processing.local_exposure.shadow_threshold_strength", "Shadow Threshold Strength"), &settings.ShadowThresholdStrength, 0.f, 1.f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.local_exposure.shadow_threshold_tooltip", "Protects tones near middle grey before shadow lifting begins."));
}

void LocalExposure::RestoreDefaultSettings()
{
	settings = {};
}

void LocalExposure::LoadSettings(json& o_json)
{
	settings = o_json;
}

void LocalExposure::SaveSettings(json& o_json)
{
	o_json = settings;
}

uint LocalExposure::MipCount(uint a_width, uint a_height)
{
	uint mips = 1;
	uint w = a_width, h = a_height;
	while (w > 1 && h > 1 && mips < s_MaxMips) {
		w = (w + 1) / 2;
		h = (h + 1) / 2;
		mips++;
	}
	return mips;
}

LocalExposure::LocalExposureCB LocalExposure::Constants(uint a_inputWidth, uint a_inputHeight, uint a_blurWidth, uint a_blurHeight) const
{
	const float blurRadius = std::min(
		a_blurWidth * std::clamp(settings.BlurredLuminanceKernelSize, 0.f, 100.f) * 0.005f,
		(float)s_MaxBlurRadius);
	return {
		.ManualExposure = settings.Exposure,
		.Strength = std::clamp(settings.Strength, 0.f, 1.f),
		.HighlightContrast = std::clamp(settings.HighlightContrast, 0.f, 1.f),
		.ShadowContrast = std::clamp(settings.ShadowContrast, 0.f, 1.f),
		.DetailStrength = std::clamp(settings.DetailStrength, 0.f, 2.f),
		.BaseBlend = std::clamp(settings.BaseBlend, 0.f, 1.f),
		.BlurRadius = blurRadius,
		.MiddleGreyBias = settings.MiddleGreyBias,
		.HighlightThreshold = std::max(settings.HighlightThreshold, 0.f),
		.ShadowThreshold = std::max(settings.ShadowThreshold, 0.f),
		.HighlightThresholdStrength = std::clamp(settings.HighlightThresholdStrength, 0.f, 1.f),
		.ShadowThresholdStrength = std::clamp(settings.ShadowThresholdStrength, 0.f, 1.f),
		.InputWidth = a_inputWidth,
		.InputHeight = a_inputHeight,
		.BlurredWidth = a_blurWidth,
		.BlurredHeight = a_blurHeight,
		.LogLuminanceMin = -13.f,
		.LogLuminanceMax = 18.f,
		.Padding1 = {},
	};
}
