#include "LensFlare.h"

#include "CSEditor/SceneManager/SceneWidgetInterceptor.h"
#include "Features/PostProcessing.h"
#include "I18n/I18n.h"
#include "Menu/MenuIcons.h"
#include "State.h"
#include "Util.h"
#include "Utils/DebugView.h"

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	LensFlare::Settings,
	Intensity,
	ThresholdEV,
	ThresholdRange,
	GhostStrength,
	GhostChromaShift,
	GhostModeInt,
	FFTResolution,
	KernelScale,
	FStop,
	ApertureBlades,
	ApertureRotation,
	HaloStrength,
	HaloRadius,
	HaloWidth,
	HaloCompression,
	HaloChromaShift,
	Tint,
	GLocalMask,
	Ghosts)

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	LensFlare::GhostSettings,
	Color,
	Scale,
	Enabled,
	KernelScale)

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	LensFlare::DebugSettings,
	blurIterations,
	disableThreshold,
	disableGhosts,
	disableBlur)

uint LensFlare::NormaliseFFTResolution(int a_resolution)
{
	const uint clamped = std::clamp(static_cast<uint>(std::max(a_resolution, 0)), FFT_MIN, FFT_MAX);
	return std::bit_ceil(clamped);
}

LensFlare::LensFlare()
{
	CS_BIND_SETTINGS("PostProcessing.LensFlare", settings, FFTResolution, GhostModeInt);
}

void LensFlare::DrawSettings()
{
	auto tooltip = [](const char* text) {
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(text);
	};

	ImGui::SliderFloat(T("feature.post_processing.lens_flare.intensity", "Intensity"), &settings.Intensity, 0.0f, 1.0f, "%.3f");
	tooltip(T("feature.post_processing.lens_flare.tooltip_intensity", "Master intensity for the entire lens flare effect"));
	ImGui::ColorEdit3(T("feature.post_processing.lens_flare.tint", "Tint"), settings.Tint.data());
	tooltip(T("feature.post_processing.lens_flare.tooltip_tint", "Radial color gradient applied to the flare effect"));

	// Threshold
	ImGui::SeparatorText(T("feature.post_processing.lens_flare.threshold", "Threshold"));
	ImGui::SliderFloat(T("feature.post_processing.lens_flare.threshold_ev", "Threshold (Neutral EV100)"), &settings.ThresholdEV, -7.0f, 23.0f, "%+.2f EV100");
	tooltip(T("feature.post_processing.lens_flare.threshold_ev_hint", "Threshold on the RGB average before exposure. EV100 denotes equivalent neutral luminance on the Physical Sky / Linear Lighting scale: 0 EV100 = approximately RGB 0.125 = 0.125 cd/m2 for neutral gray (K = 12.5). Colored pixels are not thresholded by luminance."));
	ImGui::SliderFloat(T("feature.post_processing.lens_flare.threshold_range", "Threshold Range"), &settings.ThresholdRange, 0.01f, 5.0f, "%.3f");
	tooltip(T("feature.post_processing.lens_flare.tooltip_threshold_range", "Fade range for the threshold cutoff"));

	// Ghost Settings
	ImGui::SeparatorText(T("feature.post_processing.lens_flare.ghost_settings", "Ghost Settings"));

	{
		const char* modeNames[] = {
			T("feature.post_processing.lens_flare.ghost_mode_fast", "Fast (Procedural)"),
			T("feature.post_processing.lens_flare.ghost_mode_quality", "Quality (FFT Bokeh)"),
			T("feature.post_processing.lens_flare.ghost_mode_ultra", "Ultra (Per-Ghost FFT)")
		};
		Util::Combo(T("feature.post_processing.lens_flare.ghost_mode", "Ghost Mode"), settings.GhostModeInt, modeNames, 3);
		tooltip(T("feature.post_processing.lens_flare.tooltip_ghost_mode",
			"Fast: procedural radial ghosts (low cost).\n"
			"Quality: FFT convolution with bokeh shape.\n"
			"Ultra: per-ghost kernel sizes via multi-pass FFT (expensive)."));
	}

	if (settings.GhostModeInt == static_cast<int>(GhostMode::Quality) || settings.GhostModeInt == static_cast<int>(GhostMode::Ultra)) {
		// Procedural aperture settings. The Cinematic Camera owns the physical
		// aperture while active; show the effective values read-only.
		const auto* cam = owner ? owner->GetActivePhysicalCameraState() : nullptr;

		int apertureBlades = settings.ApertureBlades;
		if (cam)
			apertureBlades = cam->ApertureBladeCount;
		float fStop = settings.FStop;
		if (cam)
			fStop = cam->FNumber;
		float apertureRotation = settings.ApertureRotation;
		if (cam)
			apertureRotation = cam->ApertureBladeRotationDeg;

		if (cam)
			DrawCameraControlledNote();
		ImGui::BeginDisabled(cam != nullptr);
		{
			const SceneWidgetInterceptor::ProxyScope proxy(&settings.ApertureBlades, 1.0f);
			ImGui::SliderInt(T("feature.post_processing.lens_flare.aperture_blades", "Aperture Blades"), &apertureBlades, 3, 10);
		}
		tooltip(T("feature.post_processing.lens_flare.tooltip_aperture_blades", "Number of aperture blades for the procedural bokeh shape."));

		{
			const SceneWidgetInterceptor::ProxyScope proxy(&settings.FStop, 1.0f);
			ImGui::SliderFloat(T("feature.post_processing.lens_flare.f_stop", "F-Stop"), &fStop, 1.0f, 22.0f, "F%.1f");
		}
		tooltip(T("feature.post_processing.lens_flare.tooltip_f_stop",
			"Aperture f-number (e.g. F2.8). Smaller = larger aperture.\n"
			"Controls the bokeh shape characteristics."));

		{
			const SceneWidgetInterceptor::ProxyScope proxy(&settings.ApertureRotation, 1.0f);
			ImGui::SliderFloat(T("feature.post_processing.lens_flare.aperture_rotation", "Aperture Rotation"), &apertureRotation, -180.0f, 180.0f, "%.1f deg");
		}
		tooltip(T("feature.post_processing.lens_flare.tooltip_aperture_rotation", "Rotation of the procedural aperture."));
		ImGui::EndDisabled();

		if (!cam && !SceneWidgetInterceptor::IsArmed()) {
			settings.ApertureBlades = apertureBlades;
			settings.FStop = fStop;
			settings.ApertureRotation = apertureRotation;
		}

		// FFT Resolution
		{
			const char* resNames[] = { "128", "256", "512", "1024" };
			int resValues[] = { 128, 256, 512, 1024 };
			int curIdx = 1;
			for (int i = 0; i < 4; i++)
				if (resValues[i] == settings.FFTResolution)
					curIdx = i;

			ImGui::BeginDisabled(SceneWidgetInterceptor::IsArmed());
			if (ImGui::Combo(T("feature.post_processing.lens_flare.fft_resolution", "FFT Resolution"), &curIdx, resNames, 4))
				settings.FFTResolution = resValues[curIdx];
			ImGui::EndDisabled();

			tooltip(T("feature.post_processing.lens_flare.tooltip_fft_resolution", "Resolution of the FFT convolution. Higher = sharper bokeh ghost shapes but more expensive."));
		}

		ImGui::SliderFloat(T("feature.post_processing.lens_flare.kernel_scale", "Kernel Scale"), &settings.KernelScale, 0.01f, 0.5f, "%.3f");
		tooltip(T("feature.post_processing.lens_flare.tooltip_kernel_scale",
			"Base size of the bokeh kernel relative to FFT resolution.\n"
			"Per-ghost scales multiply this value in Ultra mode."));
	}

	ImGui::SliderFloat(T("feature.post_processing.lens_flare.ghost_strength", "Ghost Strength"), &settings.GhostStrength, 0.0f, 1.0f, "%.3f");
	ImGui::SliderFloat(T("feature.post_processing.lens_flare.ghost_chroma_shift", "Ghost Chroma Shift"), &settings.GhostChromaShift, 0.0f, 0.1f, "%.4f");
	ImGui::Checkbox(T("feature.post_processing.lens_flare.non_intrusive_ghosts", "Non-intrusive Ghosts"), &settings.GLocalMask);
	tooltip(T("feature.post_processing.lens_flare.tooltip_non_intrusive_ghosts", "Only apply ghost flaring when looking directly at light sources"));

	if (ImGui::TreeNode(T("feature.post_processing.lens_flare.custom_ghost_colors_scales", "Custom Ghost Colors & Scales"))) {
		for (int i = 0; i < NUM_GHOSTS; i++) {
			ImGui::PushID(i);
			char label[32];
			snprintf(label, sizeof(label), T("feature.post_processing.lens_flare.ghost", "Ghost %d"), i + 1);
			if (ImGui::TreeNode(label)) {
				ImGui::Checkbox(T("feature.post_processing.lens_flare.enabled", "Enabled"), &settings.Ghosts[i].Enabled);
				ImGui::ColorEdit4(T("feature.post_processing.lens_flare.color", "Color"), settings.Ghosts[i].Color.data());
				ImGui::SliderFloat(T("feature.post_processing.lens_flare.scale", "Scale"), &settings.Ghosts[i].Scale, -15.0f, 15.0f, "%.2f");
				if (settings.GhostModeInt == static_cast<int>(GhostMode::Ultra)) {
					ImGui::SliderFloat(T("feature.post_processing.lens_flare.kernel_scale_2", "Kernel Scale"), &settings.Ghosts[i].KernelScale, 0.1f, 4.0f, "%.2fx");
					tooltip(T("feature.post_processing.lens_flare.tooltip_ghost_kernel_scale",
						"Multiplier on global Kernel Scale.\n"
						"1x = same as global, <1 = sharper, >1 = softer.\n"
						"Each distinct value requires a separate FFT pass."));
				}
				ImGui::TreePop();
			}
			ImGui::PopID();
		}
		ImGui::BeginDisabled(SceneWidgetInterceptor::IsArmed());
		if (Util::Button(T("feature.post_processing.lens_flare.reset_ghosts_to_default", "Reset Ghosts to Default"))) {
			GhostSettings defaults[NUM_GHOSTS] = {
				{ { { 1.0f, 0.8f, 0.4f, 1.0f } }, -1.5f, true, 1.0f },
				{ { { 1.0f, 1.0f, 0.6f, 1.0f } }, 2.5f, true, 1.0f },
				{ { { 0.8f, 0.8f, 1.0f, 1.0f } }, -5.0f, true, 1.0f },
				{ { { 0.5f, 1.0f, 0.4f, 1.0f } }, 10.0f, true, 1.0f },
				{ { { 0.5f, 0.8f, 1.0f, 1.0f } }, 0.7f, true, 1.0f },
				{ { { 0.9f, 1.0f, 0.8f, 1.0f } }, -0.4f, true, 1.0f },
				{ { { 1.0f, 0.8f, 0.4f, 1.0f } }, -0.2f, true, 1.0f },
				{ { { 0.9f, 0.7f, 0.7f, 1.0f } }, -0.1f, true, 1.0f },
			};
			std::memcpy(settings.Ghosts.data(), defaults, sizeof(settings.Ghosts));
		}
		ImGui::EndDisabled();
		ImGui::TreePop();
	}

	// Halo Settings
	ImGui::SeparatorText(T("feature.post_processing.lens_flare.halo_settings", "Halo Settings"));
	ImGui::SliderFloat(T("feature.post_processing.lens_flare.halo_strength", "Halo Strength"), &settings.HaloStrength, 0.0f, 1.0f, "%.3f");
	ImGui::SliderFloat(T("feature.post_processing.lens_flare.halo_radius", "Halo Radius"), &settings.HaloRadius, 0.0f, 1.0f, "%.3f");
	ImGui::SliderFloat(T("feature.post_processing.lens_flare.halo_width", "Halo Width"), &settings.HaloWidth, 0.0f, 1.0f, "%.3f");
	ImGui::SliderFloat(T("feature.post_processing.lens_flare.halo_compression", "Halo Compression"), &settings.HaloCompression, 0.1f, 2.0f, "%.3f");
	tooltip(T("feature.post_processing.lens_flare.tooltip_halo_compression", "Fisheye distortion strength for the halo effect"));
	ImGui::SliderFloat(T("feature.post_processing.lens_flare.halo_chroma_shift", "Halo Chroma Shift"), &settings.HaloChromaShift, 0.0f, 0.1f, "%.4f");
}

void LensFlare::DrawDebugSection()
{
	auto tooltip = [](const char* text) {
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(text);
	};

	{
		Util::SectionCard card("##LensFlareOverrides", ICON_TI_ADJUSTMENTS_HORIZONTAL, T("feature.post_processing.lens_flare.debug_card_overrides", "Stage Overrides"));
		ImGui::Checkbox(T("feature.post_processing.lens_flare.disable_threshold", "Disable Threshold"), &debugsettings.disableThreshold);
		ImGui::Checkbox(T("feature.post_processing.lens_flare.disable_ghosts", "Disable Ghosts"), &debugsettings.disableGhosts);
		ImGui::Checkbox(T("feature.post_processing.lens_flare.disable_blur", "Disable Blur"), &debugsettings.disableBlur);
		ImGui::SliderInt(T("feature.post_processing.lens_flare.blur_iterations", "Blur Iterations"), &debugsettings.blurIterations, 1, 4);
		tooltip(T("feature.post_processing.lens_flare.tooltip_blur_iterations", "Kawase blur cycles (down+up). 1 = sharp, 2+ = smoother"));
	}
}

void LensFlare::RestoreDefaultSettings()
{
	settings = {};
}

void LensFlare::LoadSettings(json& o_json)
{
	settings = o_json;
}

void LensFlare::SaveSettings(json& o_json)
{
	o_json = settings;
}

std::vector<LensFlare::KernelGroup> LensFlare::KernelGroups(uint32_t a_activeGhostMask) const
{
	std::vector<KernelGroup> groups;

	if (static_cast<GhostMode>(settings.GhostModeInt.Get()) == GhostMode::Ultra) {
		// Group enabled ghosts by effective kernel scale (merge similar within 0.001)
		for (int i = 0; i < NUM_GHOSTS; i++) {
			if (!(a_activeGhostMask & (1u << i)))
				continue;
			float ks = settings.KernelScale * settings.Ghosts[i].KernelScale;  // effective scale
			bool merged = false;
			for (auto& g : groups) {
				if (std::abs(g.kernelScale - ks) < 0.001f) {
					g.ghostMask |= (1u << i);
					merged = true;
					break;
				}
			}
			if (!merged) {
				if ((int)groups.size() < MAX_KERNEL_GROUPS) {
					groups.push_back({ ks, 1u << (uint)i });
				} else {
					// Overflow: merge into closest existing group
					float bestDist = 1e9f;
					int bestIdx = 0;
					for (int g = 0; g < (int)groups.size(); g++) {
						float d = std::abs(groups[g].kernelScale - ks);
						if (d < bestDist) {
							bestDist = d;
							bestIdx = g;
						}
					}
					groups[bestIdx].ghostMask |= (1u << i);
				}
			}
		}
	}

	if (groups.empty()) {
		// Quality mode or no Ultra groups: single pass with global KernelScale
		groups.push_back({ settings.KernelScale, a_activeGhostMask });
	}
	return groups;
}

LensFlare::LensFlareCB LensFlare::BuildConstants(uint a_width, uint a_height) const
{
	LensFlareCB data = {};
	data.ThresholdLevel = std::exp2f(settings.ThresholdEV - 3.0f);  // EV100 → linear luminance
	data.ThresholdRange = settings.ThresholdRange;
	data.DisableThreshold = debugsettings.disableThreshold;
	data.GhostStrength = settings.GhostStrength;
	data.GhostChromaShift = settings.GhostChromaShift;
	data.HaloStrength = settings.HaloStrength;
	data.HaloRadius = settings.HaloRadius;
	data.HaloWidth = settings.HaloWidth;
	data.HaloCompression = settings.HaloCompression;
	data.HaloChromaShift = settings.HaloChromaShift;
	data.Intensity = settings.Intensity;
	data.FFTResolution = NormaliseFFTResolution(settings.FFTResolution);
	std::memcpy(data.Tint, settings.Tint.data(), sizeof(float) * 3);
	data.GLocalMask = settings.GLocalMask ? 1 : 0;

	const auto* cam = owner ? owner->GetActivePhysicalCameraState() : nullptr;
	const float fStop = cam ? cam->FNumber : settings.FStop;
	const int apertureBlades = cam ? cam->ApertureBladeCount : settings.ApertureBlades;
	const float apertureRotationDeg = cam ? cam->ApertureBladeRotationDeg : settings.ApertureRotation;

	uint enabledMask = 0;
	for (int i = 0; i < NUM_GHOSTS; i++) {
		std::memcpy(&data.GhostColors[i * 4], settings.Ghosts[i].Color.data(), sizeof(float) * 4);
		data.GhostScalesPacked[i] = settings.Ghosts[i].Scale;
		// Effective kernel scale = global * per-ghost multiplier
		data.GhostKernelScalesPacked[i] = settings.KernelScale * settings.Ghosts[i].KernelScale;
		if (settings.Ghosts[i].Enabled)
			enabledMask |= (1u << i);
	}
	data.ActiveGhostMask = enabledMask;
	data.KernelScale = settings.KernelScale;
	data.AspectRatio = (float)a_width / (float)a_height;
	data.ApertureBlades = apertureBlades;
	data.ApertureRotation = apertureRotationDeg * 3.14159265358979323846f / 180.0f;  // degrees → radians
	data.ApertureSize = 1.0f / std::max(fStop, 1.0f);

	// Compute PadScale based on mode
	GhostMode mode = static_cast<GhostMode>(settings.GhostModeInt.Get());
	float maxKernelScale = settings.KernelScale;  // Quality mode: use global directly
	if (mode == GhostMode::Ultra) {
		// Ultra: PadScale based on max effective scale across enabled ghosts
		maxKernelScale = 0.0f;
		for (int i = 0; i < NUM_GHOSTS; i++) {
			if (settings.Ghosts[i].Enabled)
				maxKernelScale = std::max(maxKernelScale, settings.KernelScale * settings.Ghosts[i].KernelScale);
		}
		if (maxKernelScale == 0.0f)
			maxKernelScale = settings.KernelScale;  // fallback if none enabled
	}
	data.PadScale = std::clamp(1.0f - maxKernelScale, 0.1f, 1.0f);
	return data;
}
