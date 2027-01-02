#include "MotionBlur.h"

#include "CSEditor/SceneManager/SceneWidgetInterceptor.h"
#include "Features/PostProcessing.h"
#include "Features/Upscaling.h"
#include "Util.h"

#include <cstdio>

#pragma warning(disable: 4324)

// Define serialization for settings
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	MotionBlur::Settings,
	VelocityScale,
	SampleCount,
	ScalePreset)

void MotionBlur::RestoreDefaultSettings()
{
	// Reset to defaults
	settings = Settings{};
	settings.VelocityScale = 300.0f;
	settings.SampleCount = 8;  // 8 base samples = 16 actual samples
	settings.ScalePreset = MotionScale::Medium;
}

void MotionBlur::LoadSettings(json& j)
{
	try {
		settings = j;

		// Enforce valid ranges
		settings.VelocityScale = std::clamp(settings.VelocityScale, 10.0f, 800.0f);
		settings.SampleCount = std::clamp(settings.SampleCount, 8, 16);

		// Ensure valid enum value
		int scalePreset = static_cast<int>(settings.ScalePreset);
		if (scalePreset < 0 || scalePreset > 4) {
			settings.ScalePreset = MotionScale::Medium;
		}
	} catch (json::exception&) {
		RestoreDefaultSettings();
	}
}

void MotionBlur::SaveSettings(json& j)
{
	j = settings;
}

void MotionBlur::DrawSettings()
{
	// Motion scale presets
	const char* presets[] = {
		T("feature.post_processing.motion_blur.preset_very_short", "Very Short"),
		T("feature.post_processing.motion_blur.preset_short", "Short"),
		T("feature.post_processing.motion_blur.preset_medium", "Medium"),
		T("feature.post_processing.motion_blur.preset_long", "Long"),
		T("feature.post_processing.motion_blur.preset_very_long", "Very Long")
	};

	const auto* cam = owner ? owner->GetActivePhysicalCameraState() : nullptr;
	if (cam)
		DrawCameraControlledNote(T("feature.post_processing.motion_blur.controlled_by_shutter", "Motion length follows Cinematic Camera's shutter angle."));
	ImGui::BeginDisabled(cam != nullptr);

	{
		int preset = static_cast<int>(settings.ScalePreset);
		const SceneWidgetInterceptor::ProxyScope proxy(&settings.ScalePreset, 1.0f);
		if (ImGui::Combo(T("feature.post_processing.motion_blur.motion_length", "Motion Length"), &preset, presets, IM_ARRAYSIZE(presets)) && !SceneWidgetInterceptor::IsArmed())
			settings.ScalePreset = static_cast<MotionScale>(preset);
	}

	ImGui::EndDisabled();
	if (cam) {
		char scale[128];
		std::snprintf(scale, sizeof(scale), T("feature.post_processing.motion_blur.effective_shutter_scale", "Effective Velocity Scale (shutter %.0f°): %.0f"),
			cam->ShutterAngleDeg,
			std::clamp(CinematicCamera::kMotionBlurReferenceScale * cam->ShutterAngleDeg / 180.0f, 10.0f, 800.0f));
		Util::SettingHint(scale, false);
	}

	// Samples (each UI sample represents 2 actual samples)
	ImGui::SliderInt(T("feature.post_processing.motion_blur.samples", "Samples"), &settings.SampleCount, 8, 16, "%d");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.motion_blur.sample_count_is_doubled_internally_for_smoother_results", "Sample count is doubled internally for smoother results.\nMore samples = better quality but slower performance"));
}

MotionBlur::FrameConstants MotionBlur::Constants(float2 a_targetResolution) const
{
	float velocityScale = GetScaleValueFromPreset(settings.ScalePreset);
	if (const auto* cam = owner ? owner->GetActivePhysicalCameraState() : nullptr) {
		velocityScale = std::clamp(CinematicCamera::kMotionBlurReferenceScale * cam->ShutterAngleDeg / 180.0f, 10.0f, 800.0f);
	}
	float2 velocityTextureScale = { 1.0f, 1.0f };

	auto& upscaling = globals::features::upscaling;
	if (upscaling.loaded && upscaling.IsUpscalingActive()) {
		velocityTextureScale.x = std::clamp(upscaling.resolutionScale.x, 0.0f, 1.0f);
		velocityTextureScale.y = std::clamp(upscaling.resolutionScale.y, 0.0f, 1.0f);
	}

	FrameConstants constants;
	constants.blur = {
		.VelocityParams = { velocityScale, velocityTextureScale.x, velocityTextureScale.y, 0.0f },
		.SampleCount = (settings.SampleCount * 2) & ~1  // Double and ensure it's always even
	};
	constants.reduction = {
		.VelocityParams = { velocityScale, velocityTextureScale.x, velocityTextureScale.y, 0.0f },
		.TargetResolution = { a_targetResolution.x, a_targetResolution.y, 0.0f, 0.0f }
	};
	return constants;
}
