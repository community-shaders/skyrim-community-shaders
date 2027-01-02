#include "ScreenSpaceGI.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/Publication.h"

#include "../I18n/I18n.h"
#include "CSEditor/SceneManager/SceneWidgetInterceptor.h"
#include "Diagnostics/Capture/Helpers.h"
#include "ScreenSpaceGI/ScreenSpaceGIPasses.h"
#include "State.h"
#include "Util.h"
#include "Utils/GameThread.h"

#include <string_view>

#define I18N_KEY_PREFIX "feature.screen_space_gi."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	ScreenSpaceGI::Settings,
	Enabled,
	EnableGI,
	EnableExperimentalSpecularGI,
	EnableVanillaSSAO,
	NumSlices,
	NumSteps,
	ResolutionMode,
	MinScreenRadius,
	AORadius,
	GIRadius,
	Thickness,
	DepthFadeRange,
	GISaturation,
	GIDistanceCompensation,
	AOPower,
	GIStrength,
	EnableTemporalDenoiser,
	EnableBlur,
	DepthDisocclusion,
	NormalDisocclusion,
	MaxAccumFrames,
	BlurRadius,
	DistanceNormalisation)

////////////////////////////////////////////////////////////////////////////////////

ScreenSpaceGI::ScreenSpaceGI()
{
	CS_BIND_SETTINGS("ScreenSpaceGI", settings, Enabled, EnableGI, EnableExperimentalSpecularGI, ResolutionMode, EnableTemporalDenoiser, EnableBlur);
}

void ScreenSpaceGI::RestoreDefaultSettings()
{
	settings = {};
}

void ScreenSpaceGI::ApplyPreset(Preset a_preset)
{
	struct Values
	{
		uint slices, steps;
		std::optional<int> resolutionMode;  // none keeps the player's
		bool gi;
	};
	// In Preset's order.
	static constexpr Values kValues[]{
		{ 1, 6, std::nullopt, false },
		{ 10, 12, 2, true },
		{ 4, 8, 1, true },
		{ 4, 8, 0, true },
		{ 8, 10, 0, true },
	};
	const auto& values = kValues[static_cast<std::size_t>(a_preset)];
	settings.EnableBlur = true;
	settings.NumSlices = values.slices;
	settings.NumSteps = values.steps;
	if (values.resolutionMode)
		settings.ResolutionMode = *values.resolutionMode;
	settings.EnableGI = values.gi;
}

bool ScreenSpaceGI::FrameSpecularGI() const
{
	return settings.EnableExperimentalSpecularGI.Adopted();
}

void ScreenSpaceGI::DrawSettings()
{
	static bool showAdvanced;

	///////////////////////////////
	ImGui::SeparatorText(T(TKEY("toggles"), "Toggles"));

	ImGui::Checkbox(T(TKEY("show_advanced"), "Show Advanced Options"), &showAdvanced);

	if (ImGui::BeginTable("Toggles", 4)) {
		ImGui::TableNextColumn();
		Util::Checkbox(T(TKEY("enabled"), "Enabled"), settings.Enabled);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("enabled_tooltip"), "Enable Screen Space Global Illumination. When disabled, all other settings are ignored."));
		}

		ImGui::TableNextColumn();
		{
			auto ilToggleGuard = Util::DisableGuard(!settings.Enabled);
			Util::Checkbox(T(TKEY("indirect_lighting"), "Indirect Lighting (IL)"), settings.EnableGI);
		}
		ImGui::TableNextColumn();
		{
			ImGui::Checkbox(T(TKEY("vanilla_ssao"), "Vanilla SSAO"), &settings.EnableVanillaSSAO);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("vanilla_ssao_tooltip"), "Enable Skyrim's built-in SSAO. Usually disabled when using SSGI to avoid double-darkening."));
			}
		}
		ImGui::TableNextColumn();
		if (showAdvanced) {
			Util::Checkbox(T(TKEY("hq_specular_il"), "(Experimental) HQ Specular IL"), settings.EnableExperimentalSpecularGI);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::Text("%s", T(TKEY("hq_specular_il_tooltip"), "An experimental specular GI that is more accurate but requires more samples. Won't be blurred."));
		}

		ImGui::EndTable();
	}

	///////////////////////////////
	ImGui::SeparatorText(T(TKEY("quality_performance"), "Quality/Performance"));

	{
		auto qualityGuard = Util::DisableGuard(!settings.Enabled);

		// A preset button writes several settings at once, which the per-control override system
		// cannot represent, so hide it while a Scene Manager replica is borrowing this panel.
		if (!SceneWidgetInterceptor::IsArmed() && ImGui::BeginTable("Presets", 5)) {
			ImGui::TableNextColumn();
			if (Util::Button(T(TKEY("ao_only"), "AO only"), { -1, 0 }))
				ApplyPreset(Preset::AOOnly);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("minimal_preset_tooltip"), "1 Slice, 6 Steps, blur enabled, no GI\n"));
			}

			ImGui::TableNextColumn();
			if (Util::Button(T(TKEY("low"), "Low"), { -1, 0 }))
				ApplyPreset(Preset::Low);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::Text("%s", T(TKEY("low_tooltip"), "Quarter res and blurry."));

			ImGui::TableNextColumn();
			if (Util::Button(T(TKEY("standard"), "Standard"), { -1, 0 }))
				ApplyPreset(Preset::Standard);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::Text("%s", T(TKEY("standard_tooltip"), "Half res and somewhat stable."));

			ImGui::TableNextColumn();
			if (Util::Button(T(TKEY("extreme"), "Extreme"), { -1, 0 }))
				ApplyPreset(Preset::Extreme);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::Text("%s", T(TKEY("extreme_tooltip"), "Full res and clean."));

			ImGui::TableNextColumn();
			if (Util::Button(T(TKEY("reference"), "Reference"), { -1, 0 }))
				ApplyPreset(Preset::Reference);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::Text("%s", T(TKEY("reference_tooltip"), "Reference mode."));

			ImGui::EndTable();
		}

		if (showAdvanced) {
			ImGui::SliderInt(T(TKEY("slices"), "Slices"), (int*)&settings.NumSlices, 1, 10, "%d", ImGuiSliderFlags_AlwaysClamp);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::Text("%s", T(TKEY("slices_tooltip"),
									  "How many directions do the samples take.\n"
									  "Controls noise."));

			ImGui::SliderInt(T(TKEY("steps_per_slice"), "Steps Per Slice"), (int*)&settings.NumSteps, 1, 20, "%d", ImGuiSliderFlags_AlwaysClamp);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::Text("%s", T(TKEY("steps_per_slice_tooltip"),
									  "How many samples does it take in one direction.\n"
									  "Controls accuracy of lighting, and noise when effect radius is large."));
		}

		if (ImGui::BeginTable("Less Work", 3, ImGuiTableFlags_SizingStretchSame)) {
			ImGui::TableNextColumn();
			Util::RadioButton(T(TKEY("full_res"), "Full Res"), settings.ResolutionMode, 0);
			ImGui::TableNextColumn();
			Util::RadioButton(T(TKEY("half_res"), "Half Res"), settings.ResolutionMode, 1);
			ImGui::TableNextColumn();
			Util::RadioButton(T(TKEY("quarter_res"), "Quarter Res"), settings.ResolutionMode, 2);

			ImGui::EndTable();
		}
	}

	///////////////////////////////
	ImGui::SeparatorText(T(TKEY("visual"), "Visual"));

	{
		auto visualGuard = Util::DisableGuard(!settings.Enabled);

		ImGui::SliderFloat(T(TKEY("ao_power"), "AO Power"), &settings.AOPower, 0.f, 6.f, "%.2f");

		{
			auto ilGuard = Util::DisableGuard(!settings.EnableGI);
			ImGui::SliderFloat(T(TKEY("il_source_brightness"), "IL Source Brightness"), &settings.GIStrength, 0.f, 6.f, "%.2f");
		}

		ImGui::Separator();

		ImGui::SliderFloat(T(TKEY("ao_radius"), "AO radius"), &settings.AORadius, 10.f, 1024.0f, "%.1f units");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			std::vector<std::string> tooltipLines = {
				T(TKEY("ao_radius_tooltip"), "A smaller radius produces tighter AO."),
				Util::Units::FormatDistance(settings.AORadius)
			};
			Util::DrawMultiLineTooltip(tooltipLines);
		}

		{
			auto ilRadiusGuard = Util::DisableGuard(!settings.EnableGI);

			ImGui::SliderFloat(T(TKEY("il_radius"), "IL radius"), &settings.GIRadius, 10.f, 1024.0f, "%.1f units");
			if (auto _tt = Util::HoverTooltipWrapper()) {
				std::vector<std::string> tooltipLines = {
					T(TKEY("il_radius_tooltip"), "A larger radius produces wider IL."),
					Util::Units::FormatDistance(settings.GIRadius)
				};
				Util::DrawMultiLineTooltip(tooltipLines);
			}
		}

		if (showAdvanced) {
			ImGui::SliderFloat(T(TKEY("min_screen_radius"), "Min Screen Radius"), &settings.MinScreenRadius, 0.f, 0.05f, "%.3f");
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::Text("%s", T(TKEY("min_screen_radius_tooltip"),
									  "The minimum screen-space effect radius as proportion of display width, to prevent far field AO being too small."));
		}

		ImGui::SliderFloat2(T(TKEY("depth_fade_range"), "Depth Fade Range"), &settings.DepthFadeRange.x, 1e4, 5e4, "%.0f units");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			std::vector<std::string> tooltipLines = {
				T(TKEY("depth_fade_range_tooltip"), "Distance range where depth-based effects fade out."),
				"Near: " + Util::Units::FormatDistance(settings.DepthFadeRange.x),
				"Far: " + Util::Units::FormatDistance(settings.DepthFadeRange.y)
			};
			Util::DrawMultiLineTooltip(tooltipLines);
		}

		if (showAdvanced) {
			ImGui::Separator();

			ImGui::SliderFloat(T(TKEY("thickness"), "Thickness"), &settings.Thickness, 0.f, 128.0f, "%.1f units");
			if (auto _tt = Util::HoverTooltipWrapper()) {
				std::vector<std::string> tooltipLines = {
					T(TKEY("thickness_tooltip"), "How thick the occluders are. Only affects AO."),
					Util::Units::FormatDistance(settings.Thickness)
				};
				Util::DrawMultiLineTooltip(tooltipLines);
			}
		}
	}

	///////////////////////////////
	ImGui::SeparatorText(T(TKEY("visual_il"), "Visual - IL"));

	{
		auto visualILGuard = Util::DisableGuard(!settings.Enabled || !settings.EnableGI);

		if (showAdvanced) {
			ImGui::SliderFloat(T(TKEY("il_distance_compensation"), "IL Distance Compensation"), &settings.GIDistanceCompensation, -5.0f, 5.0f, "%.1f");
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::Text("%s", T(TKEY("il_distance_compensation_tooltip"), "Brighten/Dimming further radiance samples."));

			ImGui::Separator();
		}

		Util::PercentageSlider(T(TKEY("il_saturation"), "IL Saturation"), &settings.GISaturation);
	}

	///////////////////////////////
	ImGui::SeparatorText(T(TKEY("denoising"), "Denoising"));

	{
		auto denoiseGuard = Util::DisableGuard(!settings.Enabled);

		if (ImGui::BeginTable("denoisers", 2)) {
			ImGui::TableNextColumn();
			Util::Checkbox(T(TKEY("temporal_denoiser"), "Temporal Denoiser"), settings.EnableTemporalDenoiser);

			ImGui::TableNextColumn();
			Util::Checkbox(T(TKEY("blur"), "Blur"), settings.EnableBlur);

			ImGui::EndTable();
		}

		if (showAdvanced) {
			ImGui::Separator();

			{
				auto temporalGuard = Util::DisableGuard(!settings.EnableTemporalDenoiser);
				ImGui::SliderInt(T(TKEY("max_frame_accumulation"), "Max Frame Accumulation"), (int*)&settings.MaxAccumFrames, 1, 64, "%d", ImGuiSliderFlags_AlwaysClamp);
				if (auto _tt = Util::HoverTooltipWrapper())
					ImGui::Text("%s", T(TKEY("max_frame_accumulation_tooltip"), "How many past frames to accumulate results with. Higher values are less noisy but potentially cause ghosting."));
			}

			ImGui::Separator();

			{
				auto disocclusionGuard = Util::DisableGuard(!settings.EnableTemporalDenoiser && !settings.EnableGI);

				Util::PercentageSlider(T(TKEY("movement_disocclusion"), "Movement Disocclusion"), &settings.DepthDisocclusion, 0.f, 20.f);
				if (auto _tt = Util::HoverTooltipWrapper())
					ImGui::Text("%s", T(TKEY("movement_disocclusion_tooltip"),
										  "If a pixel has moved too far from the last frame, its radiance will not be carried to this frame.\n"
										  "Lower values are stricter."));

				ImGui::Separator();
			}

			{
				auto blurGuard = Util::DisableGuard(!settings.EnableBlur);
				ImGui::SliderFloat(T(TKEY("blur_radius"), "Blur Radius"), &settings.BlurRadius, 0.f, 30.f, "%.1f px");

				if (showAdvanced) {
					ImGui::SliderFloat(T(TKEY("geometry_weight"), "Geometry Weight"), &settings.DistanceNormalisation, 0.f, 5.f, "%.2f");
					if (auto _tt = Util::HoverTooltipWrapper())
						ImGui::Text("%s", T(TKEY("geometry_weight_tooltip"),
											  "Higher value makes the blur more sensitive to differences in geometry."));
				}
			}
		}
	}
}

void ScreenSpaceGI::LoadSettings(json& o_json)
{
	settings = o_json;
	settings.ResolutionMode = std::clamp(settings.ResolutionMode.Get(), 0, 2);
	settings.NumSlices = std::clamp(settings.NumSlices, 1u, 10u);
	settings.NumSteps = std::clamp(settings.NumSteps, 1u, 20u);
}

void ScreenSpaceGI::SaveSettings(json& o_json)
{
	o_json = settings;
}

void ScreenSpaceGI::PostPostLoad()
{
	Diagnostics::Capture::RegisterSnapshot("ssgi.json", Diagnostics::Capture::Thread::Render, Diagnostics::Capture::Moment::StartAndEnd,
		[](std::string_view) { return globals::features::screenSpaceGI.DescribeState(); });
}

std::string ScreenSpaceGI::DescribeState() const
{
	json j;
	j["enabled"] = settings.Enabled.Get();
	j["enabledThisFrame"] = settings.Enabled.Adopted();
	j["resolutionMode"] = settings.ResolutionMode.Adopted();
	j["gi"] = settings.EnableGI.Adopted();
	j["specular"] = FrameSpecularGI();
	j["temporal"] = settings.EnableTemporalDenoiser.Adopted();
	j["blur"] = settings.EnableBlur.Adopted();
	// A flat world map turns the effect off.
	const auto& snapshot = Snapshot::Current();
	j["flatWorldMap"] = snapshot && snapshot->menus.map && globals::state->flatWorldMapLoaded;
	return j.dump(1);
}

void ScreenSpaceGI::SetupResources()
{
	ScreenSpaceGIPasses::Get().Setup();
}

void ScreenSpaceGI::Prepass()
{
	if (vanillaSSAO != settings.EnableVanillaSSAO) {
		vanillaSSAO = settings.EnableVanillaSSAO;
		ApplyVanillaSSAO();
	}
	ScreenSpaceGIPasses::Get().Prepass();
}

void ScreenSpaceGI::ClearShaderCache()
{
	globals::state->RequestHistoryReset();
}

ScreenSpaceGI::SSGICB ScreenSpaceGI::BuildConstants(float2 a_frameDim, bool a_historyValid)
{
	// The textures hold exactly the frame.
	const float2 res = a_frameDim;
	const float2 dynres = a_frameDim;

	SSGICB data;
	{
		{
			const auto& camera = Snapshot::FrameCamera::Main();
			const Matrix view = camera.GetCameraView().Transpose();
			const Matrix proj = camera.GetCameraProj().Transpose();

			data.PrevInvViewMat = prevInvView;
			data.NDCToViewMul = float4{ 2.0f / proj(0, 0), -2.0f / proj(1, 1), 0.0f, 0.0f };
			data.NDCToViewAdd = float4{ -1.0f / proj(0, 0), 1.0f / proj(1, 1), 0.0f, 0.0f };

			prevInvView = view.Invert();
		}

		data.TexDim = res;
		data.RcpTexDim = float2(1.0f) / res;
		data.FrameDim = dynres;
		data.RcpFrameDim = float2(1.0f) / dynres;
		data.HistoryValid = a_historyValid ? 1.0f : 0.0f;

		data.NumSlices = settings.NumSlices;
		data.NumSteps = settings.NumSteps;
		data.MinScreenRadius = settings.MinScreenRadius * dynres.x;

		data.EffectRadius = std::max(settings.AORadius, settings.GIRadius);
		data.AORadius = settings.AORadius / data.EffectRadius;
		data.GIRadius = settings.GIRadius / data.EffectRadius;
		data.Thickness = settings.Thickness;
		data.DepthFadeRange = settings.DepthFadeRange;
		data.DepthFadeScaleConst = 1 / (settings.DepthFadeRange.y - settings.DepthFadeRange.x);

		data.GISaturation = settings.GISaturation;
		data.GIDistanceCompensation = settings.GIDistanceCompensation;
		data.GICompensationMaxDist = settings.AORadius;

		data.AOPower = settings.AOPower;
		data.GIStrength = settings.GIStrength;

		data.DepthDisocclusion = settings.DepthDisocclusion;
		data.NormalDisocclusion = settings.NormalDisocclusion;
		data.MaxAccumFrames = settings.MaxAccumFrames;
		data.BlurRadius = settings.BlurRadius;
		data.DistanceNormalisation = settings.DistanceNormalisation;
	}

	return data;
}

void ScreenSpaceGI::ApplyVanillaSSAO()
{
	GameThread::Write("Screen Space GI: the vanilla SSAO's toggle", [on = settings.EnableVanillaSSAO] {
		// The toggle is on the ImageSpace manager's SAO blur shader.
		auto* imageSpaceManager = CS_ENGINE_READ(ImageSpace, globals::game::imageSpaceManager);
		if (auto* saoBlur = imageSpaceManager ? imageSpaceManager->GetRuntimeData().BSImagespaceShaderISSAOBlurH : nullptr)
			saoBlur->enableSAO = on;
	});
}

void ScreenSpaceGI::DataLoaded()
{
	// Before the first frame reads the toggle, or the INI's value would make the SAO's textures for the main menu.
	ApplyVanillaSSAO();
}

#undef I18N_KEY_PREFIX
