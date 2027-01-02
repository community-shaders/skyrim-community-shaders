#include "Upscaling.h"
#include "EnginePorts/ImageSpace/PostChain.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/Publication.h"

#include "../I18n/I18n.h"
#include "Diagnostics/Capture/Helpers.h"
#include "HDRDisplay.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/Frame/Variables.h"
#include "RenderGraph/Native/FrameLimiter.h"
#include "RenderGraph/Native/Native.h"
#include "RenderGraph/Native/NativeInterop.h"
#include "RenderGraph/Native/Presentation.h"
#include "ScreenshotFeature.h"
#include "State.h"
#include "Upscaling/Streamline.h"
#include "Upscaling/UpscalingPasses.h"
#include "Utils/Game.h"
#include "Utils/Switches.h"
#include "Utils/UI.h"
#include "Utils/VersionedRelocation.h"
#include <Windows.h>
#include <algorithm>
#include <cfloat>
#include <cmath>
#include <format>
#include <nlohmann/json.hpp>
#include <tuple>
#include <utility>

#include "Features/PostProcessing.h"

#define I18N_KEY_PREFIX "feature.upscaling."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	Upscaling::Settings,
	upscaleMethod,
	upscaleMethodNoDLSS,
	qualityMode,
	sharpnessFSR,
	sharpnessEnabledDLSS,
	sharpnessDLSS,
	presetDLSS,
	reflexLowLatencyMode,
	reflexLowLatencyBoost,
	reflexUseMarkersToOptimize,
	reflexUseFPSLimit,
	reflexFPSLimit,
	frameGeneration,
	frameGenMethod,
	frameGenMultiplier,
	dlssgDynamic,
	hardwareDefaultsApplied,
	vsync,
	frameRateLimitDivisor,
	limitBelowRefresh);

Upscaling::Upscaling()
{
	CS_BIND_SETTINGS("Upscaling", settings, sharpnessEnabledDLSS);
}

namespace
{
	/** @brief Whether a_method is one of the vendors' upscalers. The other methods draw at the display's size. */
	bool IsSdkMethod(Upscaling::UpscaleMethod a_method)
	{
		using enum Upscaling::UpscaleMethod;
		return a_method == kFSR || a_method == kXeSS || a_method == kDLSS;
	}
}

static bool DrawStepper(const char* a_label, int* a_index, const std::vector<const char*>& a_options, bool a_disabled = false)
{
	const int count = static_cast<int>(a_options.size());
	if (count == 0)
		return false;
	*a_index = std::clamp(*a_index, 0, count - 1);

	ImGui::BeginDisabled(a_disabled);
	const bool changed = ImGui::SliderInt(a_label, a_index, 0, count - 1, a_options[*a_index], ImGuiSliderFlags_NoInput);
	*a_index = std::clamp(*a_index, 0, count - 1);
	ImGui::EndDisabled();
	return changed;
}

static bool DrawToggleStepper(const char* a_label, bool* a_value, bool a_disabled = false)
{
	const std::vector<const char*> onOff = { T(TKEY("off"), "Off"), T(TKEY("on"), "On") };
	int idx = *a_value ? 1 : 0;
	if (DrawStepper(a_label, &idx, onOff, a_disabled)) {
		*a_value = (idx == 1);
		return true;
	}
	return false;
}

void Upscaling::DrawSettings()
{
	auto* streamline = Streamline::GetSingleton();
	const bool dlssAvailable = streamline->IsDLSSSupported();
	const bool xessAvailable = streamline->IsXeSSSupported();

	const bool dlssgAvailable = streamline->IsDLSSGSupported();
	const bool fsrfgAvailable = streamline->IsFSRFGSupported();
	const bool reflexAvailable = streamline->IsReflexSupported();

	auto selectUpscaler = [&](UpscaleMethod a_m) {
		settings.upscaleMethod = (uint)a_m;
		if (a_m != UpscaleMethod::kDLSS)
			settings.upscaleMethodNoDLSS = (uint)a_m;
	};

	ImGui::SeparatorText(T(TKEY("display_header"), "Display"));
	{
		if (IsVsyncForcedOff()) {
			bool effectiveVsync = false;
			DrawToggleStepper(T(TKEY("vsync"), "Vertical Synchronisation"), &effectiveVsync, /*disabled=*/true);
			ImGui::SameLine();
			ImGui::TextDisabled("%s", T(TKEY("vsync_dlssg"), "(forced off by DLSS-G)"));
		} else {
			DrawToggleStepper(T(TKEY("vsync"), "Vertical Synchronisation"), &settings.vsync);
		}

		// Reflex holds the limit, or CS's limiter on native's render thread.
		const bool limited = reflexAvailable || (RenderGraph::Engine::Native::Active() && RenderGraph::Engine::Native::FrameLimiter::On());
		const int refresh = GetMonitorRefreshRate();
		const std::vector<int> divisorOptions = FrameRateDivisorOptions(refresh);

		std::vector<std::string> fpsStrings;
		for (int d : divisorOptions)
			fpsStrings.push_back(d == 0 ?
									 std::string(T(TKEY("frame_rate_unlocked"), "Unlocked (variable)")) :
									 std::format("{} FPS", refresh / d));
		std::vector<const char*> fpsLabels;
		for (auto& s : fpsStrings)
			fpsLabels.push_back(s.c_str());

		// Always one of the options.
		const auto effective = std::ranges::find(divisorOptions, ResolveFrameRateDivisor(settings.frameRateLimitDivisor, refresh));
		int sel = static_cast<int>(effective - divisorOptions.begin());
		// Only an edit is stored: a slower display may not offer the saved divisor, and shows another in its place.
		if (DrawStepper(T(TKEY("frame_rate"), "Frame Rate"), &sel, fpsLabels, /*disabled=*/!limited))
			settings.frameRateLimitDivisor = divisorOptions[sel];
		if (!limited) {
			ImGui::SameLine();
			ImGui::TextDisabled("%s", T(TKEY("frame_rate_needs_reflex"), "(needs NVIDIA Reflex)"));
		}
		DrawToggleStepper(T(TKEY("limit_below_refresh"), "Limit Below Refresh Rate"), &settings.limitBelowRefresh, /*disabled=*/!limited);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(I18n::GetSingleton()->Format(TKEY("limit_below_refresh_tooltip"), { { "fps", std::format("{:.0f}", BelowRefresh(refresh)) } },
														   "For displays with a variable refresh rate (G-Sync, FreeSync): keeps the frame rate at {fps} FPS, a little under the display's refresh rate, so that no frame has to wait for the display.")
					.c_str());
	}

	ImGui::SeparatorText(T(TKEY("upscaling_header"), "Upscaling"));
	{
		std::vector<const char*> techLabels = { T(TKEY("off"), "Off"), T(TKEY("method_taa"), "TAA"), "FSR" };
		std::vector<UpscaleMethod> techMethods = { UpscaleMethod::kNONE, UpscaleMethod::kTAA, UpscaleMethod::kFSR };
		if (xessAvailable) {
			techLabels.push_back("XeSS");
			techMethods.push_back(UpscaleMethod::kXeSS);
		}
		if (dlssAvailable) {
			techLabels.push_back("DLSS");
			techMethods.push_back(UpscaleMethod::kDLSS);
		}

		// What runs, which is another method than the saved one where this GPU cannot run that.
		const UpscaleMethod running = GetUpscaleMethod();
		int techIdx = 0;
		for (int i = 0; i < static_cast<int>(techMethods.size()); ++i)
			if (running == techMethods[i])
				techIdx = i;
		if (DrawStepper(T(TKEY("upscaling_technique"), "Upscaling Technique"), &techIdx, techLabels))
			selectUpscaler(techMethods[techIdx]);

		if (streamline->IsUnavailable())
			ImGui::TextDisabled("%s", T(TKEY("sl_unavailable_note"), "Streamline could not be loaded - upscalers and frame generation are unavailable"));
		else if (streamline->IsOtherVendorGPU())
			ImGui::TextWrapped("%s", I18n::GetSingleton()->Format(TKEY("nvidia_only_note"), { { "gpu", streamline->GpuName() } },
															 "DLSS, DLSS frame generation and Reflex are not available: they need an NVIDIA graphics card, and the game runs on {gpu}.")
										 .c_str());

		const UpscaleMethod cur = GetUpscaleMethod();
		if (IsSdkMethod(cur)) {
			const std::vector<const char*> presets = {
				T(TKEY("preset_native"), "Native"),
				T(TKEY("preset_quality"), "Quality"),
				T(TKEY("preset_balanced"), "Balanced"),
				T(TKEY("preset_performance"), "Performance"),
				T(TKEY("preset_ultra_performance"), "Ultra Performance"),
			};
			int pIdx = std::clamp((int)settings.qualityMode, 0, 4);
			if (DrawStepper(T(TKEY("upscale_preset"), "Upscale Preset"), &pIdx, presets))
				settings.qualityMode = (uint)pIdx;

			if (cur == UpscaleMethod::kFSR)
				ImGui::SliderFloat(T(TKEY("sharpness"), "Sharpness"), &settings.sharpnessFSR, 0.0f, 1.0f, "%.1f");

			if (cur == UpscaleMethod::kDLSS) {
				bool sharpen = settings.sharpnessEnabledDLSS;
				if (DrawToggleStepper(T(TKEY("enable_sharpening"), "Enable Sharpening"), &sharpen))
					settings.sharpnessEnabledDLSS = sharpen;
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("%s", T(TKEY("enable_sharpening_tooltip"),
										  "Applies RCAS sharpening to the DLSS output.\n"
										  "Off by default; DLSS already resolves a sharp image."));
				}
				if (settings.sharpnessEnabledDLSS)
					ImGui::SliderFloat(T(TKEY("sharpness"), "Sharpness"), &settings.sharpnessDLSS, 0.0f, 1.0f, "%.1f");

				const char* models[] = {
					T(TKEY("dlss_model_preset_default"), "Default"),
					T(TKEY("dlss_model_preset_j"), "Preset J"),
					T(TKEY("dlss_model_preset_k"), "Preset K"),
					T(TKEY("dlss_model_preset_l"), "Preset L"),
					T(TKEY("dlss_model_preset_m"), "Preset M"),
				};
				ImGui::Combo(T(TKEY("dlss_model_preset"), "DLSS Model Preset"), (int*)&settings.presetDLSS, models, IM_ARRAYSIZE(models));
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("%s", T(TKEY("dlss_model_preset_tooltip"),
										  "Choose which DLSS AI model preset to use.\n"
										  "Each model offers different visual quality, performance, and motion stability.\n"
										  "Set to 'Default' for automatic selection based on your Upscale Preset and hardware."));
				}
			}

			// XeSS falls back silently, and its softer image looks like a broken upscaler.
			if (cur == UpscaleMethod::kXeSS && !streamline->IsXeSSHardwareAccelerated()) {
				ImGui::TextWrapped("%s", T(TKEY("xess_dp4a_note"),
											 "XeSS is running its DP4a fallback: hardware acceleration needs an Intel Arc GPU. "
											 "Expect a softer image than FSR at the same preset."));
			}
		}
	}

	ImGui::SeparatorText(T(TKEY("fg_header"), "Frame Generation"));
	{
		std::vector<const char*> fgLabels = { T(TKEY("fg_method_none"), "None") };
		std::vector<FrameGenMethod> fgMethods = { FrameGenMethod::kFSR };
		if (fsrfgAvailable) {
			fgLabels.push_back(T(TKEY("fg_method_fsr"), "FSR FG"));
			fgMethods.push_back(FrameGenMethod::kFSR);
		}
		if (dlssgAvailable) {
			fgLabels.push_back(T(TKEY("fg_method_dlssg"), "DLSS FG"));
			fgMethods.push_back(FrameGenMethod::kDLSSG);
		}

		int fgSel = 0;
		if (settings.frameGeneration) {
			const FrameGenMethod active = GetFrameGenMethod();
			for (int i = 1; i < static_cast<int>(fgMethods.size()); ++i)
				if (fgMethods[i] == active)
					fgSel = i;
		}
		if (DrawStepper(T(TKEY("fg_method"), "Frame Generation Method"), &fgSel, fgLabels)) {
			settings.frameGeneration = (fgSel != 0);
			if (fgSel != 0)
				settings.frameGenMethod = (uint)fgMethods[fgSel];
		}

		if (streamline->FSRFGLacksQueues())
			ImGui::TextWrapped("%s", T(TKEY("fg_fsr_queues_note"),
										 "FSR frame generation is not available: this graphics driver offers too few graphics queues for it. Upscaling is not affected."));

		if (settings.frameGeneration && GetFrameGenMethod() == FrameGenMethod::kDLSSG && dlssgAvailable) {
			const uint32_t maxFrames = streamline->GetDLSSGMaxFramesToGenerate();
			const uint maxMultiplier = std::clamp<uint>(maxFrames > 0u ? maxFrames + 1u : 2u, 2u, 6u);
			std::vector<std::string> multStrings = {
				streamline->IsDLSSGDynamicSupported() ? std::string(T(TKEY("fg_dynamic"), "Dynamic")) : std::string(T(TKEY("fg_auto"), "Auto"))
			};
			for (uint m = 2; m <= maxMultiplier; ++m)
				multStrings.push_back(std::format("{}x", m));
			std::vector<const char*> multStates;
			for (auto& s : multStrings)
				multStates.push_back(s.c_str());

			int multIdx = settings.dlssgDynamic ? 0 :
			                                      std::clamp((int)settings.frameGenMultiplier - 1, 1, (int)maxMultiplier - 1);
			if (DrawStepper(T(TKEY("fg_multiplier"), "Frame Generation Multiplier"), &multIdx, multStates)) {
				settings.dlssgDynamic = (multIdx == 0);
				if (multIdx >= 1)
					settings.frameGenMultiplier = (uint)(multIdx + 1);
			}
		}
	}

	if (reflexAvailable) {
		ImGui::SeparatorText(T(TKEY("ll_header"), "Low Latency"));
		const std::vector<const char*> reflexStates = { T(TKEY("off"), "Off"), T(TKEY("on"), "On"), T(TKEY("reflex_on_boost"), "On + Boost") };
		if (IsFrameGenerationActive()) {
			int idx = GetEffectiveReflex() ? (settings.reflexLowLatencyBoost ? 2 : 1) : 0;
			DrawStepper(T(TKEY("nv_reflex"), "NVIDIA Reflex Low Latency"), &idx, reflexStates, /*disabled=*/true);
			ImGui::SameLine();
			ImGui::TextDisabled("%s", FrameGenerationMethod() == FrameGen::Method::kDLSSG ?
										  T(TKEY("reflex_forced_dlssg"), "(forced on by DLSS-G)") :
										  T(TKEY("reflex_forced_fsrfg"), "(forced off by FSR frame gen)"));
		} else {
			int idx = settings.reflexLowLatencyMode ? (settings.reflexLowLatencyBoost ? 2 : 1) : 0;
			if (DrawStepper(T(TKEY("nv_reflex"), "NVIDIA Reflex Low Latency"), &idx, reflexStates)) {
				settings.reflexLowLatencyMode = (idx >= 1);
				settings.reflexLowLatencyBoost = (idx == 2);
			}
		}

		DrawToggleStepper(T(TKEY("use_markers_to_optimize"), "Use Markers To Optimize"), &settings.reflexUseMarkersToOptimize, /*disabled=*/!GetEffectiveReflex());
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextUnformatted(T(TKEY("use_markers_to_optimize_tooltip_1"), "Uses frame markers for tighter Reflex timing."));
			ImGui::TextUnformatted(T(TKEY("use_markers_to_optimize_tooltip_2"), "Try On first; turn Off if it causes stutter on your setup."));
		}

		DrawToggleStepper(T(TKEY("use_fps_limit"), "Use FPS Limit"), &settings.reflexUseFPSLimit);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextUnformatted(T(TKEY("use_fps_limit_tooltip_1"), "Uses Reflex's internal FPS cap for steadier frametimes."));
			ImGui::TextUnformatted(T(TKEY("use_fps_limit_tooltip_2"), "Can lower latency versus uncapped rendering."));
		}
		if (settings.reflexUseFPSLimit)
			ImGui::SliderFloat(T(TKEY("fps_limit"), "FPS Limit"), &settings.reflexFPSLimit, kMinReflexFps, kMaxReflexFps, "%.0f", ImGuiSliderFlags_AlwaysClamp);
	}
}

void Upscaling::SaveSettings(json& o_json)
{
	o_json = settings;
}

void Upscaling::LoadSettings(json& o_json)
{
	settings = o_json;
	for (const char* name : { "frameLimitMode", "frameGenerationForceEnable", "frameGenerationAllowInMenus", "streamlineLogLevel" })
		if (o_json.contains(name))
			logger::info("[Upscaling] The saved setting {} is from an earlier version and is no longer used", name);
	// Released versions wrote the frame generation switch under this name. o_json holds the defaults too, so it always has the new
	// name: only the user's edits and the Baseline packs say whether somebody set it. The old switch was on by default, but it had no effect on a
	// display below 120 Hz unless it was forced. So "on" is taken over only where it did something.
	if (const auto saved = o_json.find("frameGenerationMode"); saved != o_json.end() && saved->is_number_integer() && !globals::state->IsSettingChosen(this, "frameGeneration")) {
		const auto forced = o_json.find("frameGenerationForceEnable");
		const bool ran = (forced != o_json.end() && forced->is_number_integer() && forced->get<int>() != 0) || GetRefreshRate(GetDesktopWindow()) >= 120.0;
		settings.frameGeneration = saved->get<int>() != 0 && ran;
		logger::info("[Upscaling] Frame generation is {}, from the saved setting frameGenerationMode = {} of an earlier version{}",
			settings.frameGeneration ? "on" : "off", saved->get<int>(), ran ? "" : ", which did not generate frames on this display");
	}

	constexpr auto lastMethod = static_cast<uint>(UpscaleMethod::kXeSS);
	if (settings.upscaleMethod > lastMethod) {
		logger::warn("[Upscaling] Loaded upscaleMethod {} out of range, using the default", settings.upscaleMethod);
		settings.upscaleMethod = static_cast<uint>(UpscaleMethod::kFSR);
	}
	if (settings.upscaleMethodNoDLSS > lastMethod ||
		settings.upscaleMethodNoDLSS == static_cast<uint>(UpscaleMethod::kDLSS))
		settings.upscaleMethodNoDLSS = static_cast<uint>(UpscaleMethod::kFSR);

	if (settings.frameGenMethod > static_cast<uint>(FrameGenMethod::kDLSSG))
		settings.frameGenMethod = static_cast<uint>(FrameGenMethod::kDLSSG);

	if (settings.qualityMode > 4) {
		logger::warn("[Upscaling] Loaded qualityMode {} out of range, clamping to 4 (Ultra Performance)", settings.qualityMode);
		settings.qualityMode = 4;
	}
	const auto unit = [](float a_value) { return std::isfinite(a_value) ? std::clamp(a_value, 0.0f, 1.0f) : 0.0f; };
	settings.sharpnessFSR = unit(settings.sharpnessFSR);
	settings.sharpnessDLSS = unit(settings.sharpnessDLSS);
	settings.reflexFPSLimit = std::isfinite(settings.reflexFPSLimit) ? std::clamp(settings.reflexFPSLimit, kMinReflexFps, kMaxReflexFps) : 60.0f;
	if (settings.presetDLSS > 4) {
		logger::warn("[Upscaling] Loaded presetDLSS {} out of range, using the default", settings.presetDLSS);
		settings.presetDLSS = 0;
	}
	ApplyHardwareDefaults();
}

void Upscaling::RestoreDefaultSettings()
{
	settings = {};
	ApplyHardwareDefaults();
}

void Upscaling::DataLoaded()
{
	Util::DisableVanillaTAA();

	// VS_PerFrame's c44.zw subtract it from the ratios for the edge clamp.
	static auto fDRClampOffset = CS_ENGINE_READ(Ini, RE::GetINISetting("fDRClampOffset:Display"));
	fDRClampOffset->data.f = 0.0f;

	// unk88 keeps the dynamic-resolution viewport, which rounds the 16x1 lens flare visibility target to nothing.
	const auto& effects = CS_ENGINE_READ(ImageSpace, RE::ImageSpaceManager::GetSingleton())->effects;
	const auto visibilityIndex = RE::ImageSpaceManager::GetCurrentIndex(RE::ImageSpaceManager::ISLensFlareVisibility);
	if (visibilityIndex < effects.size() && effects[visibilityIndex])
		effects[visibilityIndex]->unk88 = false;
}

struct BSImageSpace_Init_FXAA
{
	static void thunk()
	{
		func();

		// Force FXAA off after the game initializes its image-space state.
		auto fxaaEnabled = reinterpret_cast<bool*>(REL::RelocationID(513281, 391028).address());
		*fxaaEnabled = false;
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

std::string Upscaling::DescribeState() const
{
	static constexpr std::array kNames{ "none", "TAA", "FSR", "DLSS", "XeSS" };
	const auto name = [](auto a_method) { return static_cast<std::size_t>(a_method) < kNames.size() ? kNames[static_cast<std::size_t>(a_method)] : "unknown"; };
	const auto* streamline = Streamline::GetSingleton();
	const auto display = Util::DisplaySize();
	const auto render = Util::RenderSize();
	json j;
	// Chosen in the menu, what the hardware leaves of it, and what the frame runs.
	j["methodSetting"] = name(settings.upscaleMethod);
	j["methodResolved"] = name(GetUpscaleMethod());
	j["methodThisFrame"] = name(FrameUpscaleMethod());
	j["qualityThisFrame"] = FrameQualityMode();
	j["supported"] = { { "resolved", streamline->IsFeatureSupportResolved() }, { "dlss", streamline->IsDLSSSupported() }, { "fsr", streamline->IsFSRSupported() },
		{ "xess", streamline->IsXeSSSupported() } };
	j["suspended"] = IsUpscalerSuspended();
	j["window"] = { { "unusable", IsWindowUnusable() }, { "unfocused", s_windowUnfocused.load() }, { "modifying", s_windowModifying.load() } };
	j["frameRendersWorld"] = FrameRendersWorld();
	j["displaySize"] = { display.x, display.y };
	j["renderSize"] = { render.x, render.y };
	j["resolutionScale"] = { resolutionScale.x, resolutionScale.y };
	j["jitter"] = { jitter.x, jitter.y };
	j["targetFrameRate"] = GetTargetFrameRate();
	j["renderedFrameRateLimit"] = GetRenderedFrameRateLimit();
	const auto frame = RenderGraph::Frame::Driver::Current().frame;
	auto& last = j["lastFrames"] = json::array();
	for (std::uint64_t i = std::min<std::uint64_t>(frame, 8); i > 0; --i)
		last.push_back(UpscalingPasses::DescribeFrame(frame - i));
	return j.dump(1);
}

std::string Upscaling::DescribeFrameGeneration() const
{
	const auto* streamline = Streamline::GetSingleton();
	json j;
	j["setting"] = settings.frameGeneration;
	j["wanted"] = FrameGen::Name(WantedFrameGeneration());
	j["thisFrame"] = FrameGen::Name(FrameGenerationMethod());
	j["presentHasInputs"] = presentHasInputs.load(std::memory_order_acquire);
	const char* const skipped = Streamline::FrameGenSkip();
	j["noInputsBecause"] = skipped ? skipped : "";
	j["windowUnusable"] = IsWindowUnusable();
	j["supported"] = { { "resolved", streamline->IsFeatureSupportResolved() }, { "dlssg", streamline->IsDLSSGSupported() },
		{ "fsrfg", streamline->IsFSRFGSupported() } };
	j["presentation"] = RenderGraph::Engine::Native::Presentation::Get().DescribeConfig();
	return j.dump(1);
}

void Upscaling::PostPostLoad()
{
	Diagnostics::Capture::RegisterSnapshot("upscaling.json", Diagnostics::Capture::Thread::Render, Diagnostics::Capture::Moment::StartAndEnd,
		[](std::string_view) { return globals::features::upscaling.DescribeState(); });
	Diagnostics::Capture::RegisterSnapshot("frame-generation.json", Diagnostics::Capture::Thread::Render, Diagnostics::Capture::Moment::StartAndEnd,
		[](std::string_view) { return globals::features::upscaling.DescribeFrameGeneration(); });

	// Calculates render resolution and temporal jitter.
	stl::write_thunk_call<Main_UpdateJitter>(Util::VersionedRelocation::RendererBeginJitterCall());

	stl::detour_thunk<BSImageSpace_Init_FXAA>(REL::RelocationID(98974, 105626));

	logger::info("[Upscaling] Installed hooks");
}

#undef I18N_KEY_PREFIX

Upscaling::UpscaleMethod Upscaling::GetUpscaleMethod() const
{
	auto* streamline = Streamline::GetSingleton();
	auto method = static_cast<UpscaleMethod>(settings.upscaleMethod);
	if (method == UpscaleMethod::kDLSS && !streamline->IsDLSSSupported()) {
		method = static_cast<UpscaleMethod>(settings.upscaleMethodNoDLSS);
		if (method == UpscaleMethod::kDLSS)
			method = UpscaleMethod::kFSR;
	}
	if (method == UpscaleMethod::kXeSS && !streamline->IsXeSSSupported())
		method = UpscaleMethod::kFSR;
	if (method == UpscaleMethod::kFSR && !streamline->IsFSRSupported())
		method = UpscaleMethod::kTAA;
	return method;
}

void Upscaling::ApplyHardwareDefaults()
{
	if (!hardwareKnown || settings.hardwareDefaultsApplied)
		return;
	settings.hardwareDefaultsApplied = true;

	// FSR is the code's default, so the value alone does not say that somebody chose it.
	if (globals::state->IsSettingChosen(this, "upscaleMethod") || settings.upscaleMethod != (uint)UpscaleMethod::kFSR)
		return;

	auto* sl = Streamline::GetSingleton();
	if (sl->IsDLSSSupported()) {
		settings.upscaleMethod = (uint)UpscaleMethod::kDLSS;
		settings.upscaleMethodNoDLSS = (uint)UpscaleMethod::kFSR;
		logger::info("[Upscaling] Hardware default: DLSS selected (NVIDIA GPU detected)");
	} else if (sl->IsXeSSHardwareAccelerated()) {
		// XeSS loads on any vendor's card, but runs its matrix-engine path only on Intel's; elsewhere FSR stays.
		settings.upscaleMethod = (uint)UpscaleMethod::kXeSS;
		logger::info("[Upscaling] Hardware default: XeSS selected (Intel GPU detected via Streamline)");
	}
}

Upscaling::FrameGenMethod Upscaling::GetFrameGenMethod() const
{
	auto* sl = Streamline::GetSingleton();
	const bool wantsDLSSG = settings.frameGenMethod == static_cast<uint>(FrameGenMethod::kDLSSG);
	return sl->IsDLSSGSupported() && (wantsDLSSG || !sl->IsFSRFGSupported()) ? FrameGenMethod::kDLSSG : FrameGenMethod::kFSR;
}

Upscaling::UpscaleMethod Upscaling::FrameUpscaleMethod() const
{
	static_assert(static_cast<std::uint32_t>(UpscaleMethod::kXeSS) == static_cast<std::uint32_t>(RenderGraph::Frame::Vars::Upscaler::XeSS));
	// None before the first adoption, so the first frames upscale nothing rather than evaluate into a texture not yet made.
	return static_cast<UpscaleMethod>(RenderGraph::Frame::Vars::Adopted(RenderGraph::Frame::Vars::UpscaleMethod()));
}

uint Upscaling::FrameQualityMode() const
{
	// The quality the adopted render size was derived from (Vars::RenderSize).
	return RenderGraph::Frame::Vars::Adopted(RenderGraph::Frame::Vars::UpscalerOptionsVar()).qualityMode;
}

FrameGen::Method Upscaling::FrameGenerationMethod() const
{
	return RenderGraph::Engine::Native::Presentation::Get().FrameMethod();
}

FrameGen::Method Upscaling::WantedFrameGeneration() const
{
	const auto* sl = Streamline::GetSingleton();
	if (!loaded || !settings.frameGeneration || !(sl->IsDLSSGSupported() || sl->IsFSRFGSupported()))
		return FrameGen::Method::kNone;
	// GetFrameGenMethod takes the one the GPU supports, whichever is chosen.
	return GetFrameGenMethod() == FrameGenMethod::kDLSSG ? FrameGen::Method::kDLSSG : FrameGen::Method::kFSR;
}

void Upscaling::WantPresentation()
{
	// Without Streamline's answer the method cannot be known yet.
	if (!loaded || !Streamline::GetSingleton()->IsFeatureSupportResolved())
		return;
	const auto method = WantedFrameGeneration();
	// DLSS-G's own vsync limit applies for the method wanted and not the one that runs now.
	RenderGraph::Engine::Native::Presentation::Get().Want(method, settings.vsync && !IsVsyncForcedOff(method == FrameGen::Method::kDLSSG));
}

void Upscaling::BeginRenderFrame()
{
	auto& hdr = globals::features::hdrDisplay;
	if (hdr.loaded)
		hdr.BeginRenderFrame();
}

int32_t GetJitterPhaseCount(int32_t renderWidth, int32_t displayWidth)
{
	const float basePhaseCount = 8.0f;
	const int32_t jitterPhaseCount = int32_t(basePhaseCount * pow((float(displayWidth) / renderWidth), 2.0f));
	return jitterPhaseCount;
}

// Calculates a Halton-sequence value for the given index and base.
static float Halton(int32_t index, int32_t base)
{
	float f = 1.0f, result = 0.0f;

	for (int32_t currentIndex = index; currentIndex > 0;) {
		f /= (float)base;
		result = result + f * (float)(currentIndex % base);
		currentIndex = (uint32_t)(floorf((float)(currentIndex) / (float)(base)));
	}

	return result;
}

void GetJitterOffset(float* outX, float* outY, int32_t index, int32_t phaseCount)
{
	const float x = Halton((index % phaseCount) + 1, 2) - 0.5f;
	const float y = Halton((index % phaseCount) + 1, 3) - 0.5f;

	*outX = x;
	*outY = y;
}

bool Upscaling::FrameRendersWorld()
{
	const auto& frame = RenderGraph::Frame::Driver::Current();
	return frame.kind == RenderGraph::Frame::Kind::World || (frame.kind == RenderGraph::Frame::Kind::FrozenWorld && frame.capture);
}

void Upscaling::ConfigureTAA()
{
	auto upscaleMethod = FrameUpscaleMethod();

	// Force temporal AA on for every method except the explicit no-AA mode.
	Util::SetTemporal(upscaleMethod != UpscaleMethod::kNONE);
}

void Upscaling::ConfigureUpscaling(std::array<float, 2>& a_jitter)
{
	const auto upscaleMethod = FrameUpscaleMethod();
	const uint qualityMode = FrameQualityMode();

	if (Util::DisplaySize().x > 0.0f && !IsWindowUnusable()) {
		WantPresentation();
		if (FrameGenerationMethod() == FrameGen::Method::kDLSSG)
			Streamline::GetSingleton()->EnsureDLSSGOptions();
	}
	Streamline::FreeUnusedDLSS(upscaleMethod == UpscaleMethod::kDLSS);

	auto state = globals::state;
	const float2 screenSize = Util::DisplaySize();

	auto screenWidth = static_cast<int>(screenSize.x);
	auto screenHeight = static_cast<int>(screenSize.y);

	// With no display size there is no render size or jitter to derive, so such a frame takes the unscaled branch.
	const bool displayKnown = screenWidth > 0 && screenHeight > 0;
	if (displayKnown && IsSdkMethod(upscaleMethod)) {
		namespace Vars = RenderGraph::Frame::Vars;
		// The adopted render size, which sized the textures this frame binds.
		const auto derived = Vars::Adopted(Vars::RenderSize());
		auto renderWidth = static_cast<int>((std::max)(derived.width, 1u));
		auto renderHeight = static_cast<int>((std::max)(derived.height, 1u));

		// Makes a preset that silently fails to apply visible.
		static std::tuple s_logged{ 0, 0, UINT_MAX };
		if (const std::tuple now{ renderWidth, renderHeight, qualityMode }; std::exchange(s_logged, now) != now)
			logger::info("[Upscaling] internal resolution {}x{} from {}x{} (quality {}, ratio {:.2f}x, method {})",
				renderWidth, renderHeight, screenWidth, screenHeight, qualityMode,
				Vars::UpscaleRatio(qualityMode), static_cast<uint>(upscaleMethod));
		resolutionScale.x = static_cast<float>(renderWidth) / static_cast<float>(screenWidth);
		resolutionScale.y = static_cast<float>(renderHeight) / static_cast<float>(screenHeight);

		auto phaseCount = GetJitterPhaseCount(renderWidth, screenWidth);

		GetJitterOffset(&jitter.x, &jitter.y, state->frameCount, phaseCount);

		a_jitter[0] = -2.0f * jitter.x / renderWidth;
		a_jitter[1] = 2.0f * jitter.y / renderHeight;
	} else {
		resolutionScale = float2{ 1.0f, 1.0f };

		jitter.x = -a_jitter[0] * screenWidth / 2.0f;

		jitter.y = a_jitter[1] * screenHeight / 2.0f;
	}
	// The jitter stays render-side (the frame camera): game-side picking and culling see an unjittered projection.

	// Only a changed value is an event. These are the options the settings choose now, which the next revision carries.
	RenderGraph::Frame::Vars::Set(RenderGraph::Frame::Vars::UpscalerOptionsVar(), { static_cast<RenderGraph::Frame::Vars::Upscaler>(GetUpscaleMethod()), settings.qualityMode },
		"Upscaling::ConfigureUpscaling");
}

void Upscaling::PostSetupResources()
{
	// The window's state does not matter here: during setup it is not in the foreground yet.
	// An overlay that hooks the window's swap chain can miss the second of two replacements close together and keep the window, and
	// then no swap chain can be made for it. So startup asks for everything it knows at once.
	WantPresentation();
}

void Upscaling::SetupResources()
{
	UpscalingPasses::Get().Setup();

	NativeVulkanDeviceInfo vulkan{};
	const bool onVulkan = RenderGraph::Engine::Native::DescribeVulkanDevice(vulkan);
	Streamline::GetSingleton()->SetNativeDevice(onVulkan ? static_cast<void*>(vulkan.physicalDevice) : nullptr, vulkan.mutableDescriptors,
		RenderGraph::Engine::Native::AdapterLuid());
	hardwareKnown = true;
	ApplyHardwareDefaults();
}

void UpdateCameraData()
{
	using func_t = decltype(&UpdateCameraData);
	static REL::Relocation<func_t> func{ RELOCATION_ID(75472, 77258) };
	func();
}

void Upscaling::PostDisplay()
{
	CS_ENGINE_READ(Renderer, globals::game::renderer)->UpdateViewPort(0, 0, 1);
	UpdateCameraData();
	Snapshot::FrameCamera::OnPastUpscale();
	globals::state->RefreshBufferDim();
}

bool Upscaling::IsUpscalingActive() const
{
	return IsSdkMethod(FrameUpscaleMethod()) && resolutionScale.x < .99f;
}

namespace
{
	/** @brief Logs the first frame of each run of frames that skip the upscaler because their schedule lacks it. Render thread. */
	void NoteEvaluateLag()
	{
		static std::uint64_t s_lastFrame = 0;
		static std::uint32_t s_logged = 0;
		const auto frame = RenderGraph::Frame::Driver::Current().frame;
		if (frame != s_lastFrame + 1 && s_logged < 16) {
			++s_logged;
			logger::info("[Upscaling] frame {}: the schedule has no upscaler passes yet (it just resumed); the display pair is sampled from the world's targets", frame);
		}
		s_lastFrame = frame;
	}
}

bool Upscaling::Upscale()
{
	ZoneScoped;

	auto* streamline = Streamline::GetSingleton();
	const auto method = FrameUpscaleMethod();
	const uint qualityMode = FrameQualityMode();

	return method == UpscaleMethod::kFSR  ? streamline->EvaluateFSR(qualityMode, settings.sharpnessFSR) :
	       method == UpscaleMethod::kDLSS ? streamline->EvaluateDLSS(qualityMode, settings.presetDLSS) :
	                                        streamline->EvaluateXeSS(qualityMode);
}

float2 Upscaling::RenderJitterUv() const
{
	const float2 display = Util::DisplaySize();
	if (!IsUpscalingActive() || display.x <= 0.0f || display.y <= 0.0f)
		return { 0.0f, 0.0f };
	return { jitter.x / (display.x * resolutionScale.x), jitter.y / (display.y * resolutionScale.y) };
}

void Upscaling::Main_UpdateJitter::thunk(RE::BSGraphics::State* a_state)
{
	auto& upscaling = globals::features::upscaling;
	upscaling.BeginRenderFrame();
	auto* streamline = Streamline::GetSingleton();
	streamline->BeginRenderFrame();
	// SimulationEnd once per snapshot (a repeated render has no new simulation), or every render frame when the render thread marks
	// the simulation (Streamline::RenderThreadSimulationMarkers). RenderSubmitStart once per render frame, at the render's start:
	// Reflex counts the GPU work submitted after it as the frame's.
	if (!Upscaling::IsWindowUnusable() && upscaling.GetEffectiveReflex()) {
		static std::uint64_t s_lastSimEndSnapshot = 0;
		static std::uint64_t s_lastSubmitFrame = UINT64_MAX;
		const auto& snapshot = Snapshot::Current();
		const std::uint64_t renderFrame = Snapshot::Render().frame;
		if (std::exchange(s_lastSubmitFrame, renderFrame) != renderFrame) {
			if (Streamline::RenderThreadSimulationMarkers() || (snapshot && s_lastSimEndSnapshot != snapshot->id)) {
				if (snapshot)
					s_lastSimEndSnapshot = snapshot->id;
				streamline->SetPCLMarker(Streamline::PclMarker::SimulationEnd);
			}
			streamline->SetPCLMarker(Streamline::PclMarker::RenderSubmitStart);
		}
	}
	upscaling.ConfigureTAA();
	auto jitter = RenderGraph::Engine::PostChain::UpdateJitter(a_state);
	upscaling.ConfigureUpscaling(jitter);
	Snapshot::FrameCamera::BeginRender(jitter);
}

void Upscaling::PrepareFrameGeneration()
{
	const auto& snapshot = Snapshot::Current();
	// A snapshot before the first game update (id 0) is the startup's: no gameplay yet.
	const bool gameplay = snapshot && snapshot->id != 0 && !snapshot->menus.paused && !snapshot->menus.main && !snapshot->menus.loading;
	auto* streamline = Streamline::GetSingleton();
	if (FrameGenerationMethod() == FrameGen::Method::kDLSSG) {
		// The mode goes off for a resize of the swap chain, and stays off until it is done.
		if (!RenderGraph::Engine::Native::Presentation::Get().Resizing()) {
			// The dynamic setting falls back to DLSS-G's own choice of multiplier where the GPU has no dynamic mode.
			const bool dynamic = settings.dlssgDynamic;
			const bool supported = streamline->IsDLSSGDynamicSupported();
			(void)streamline->SetDLSSGMode({ .on = true,
				.sizes = Streamline::Sizes::Current(),
				.numFrames = GetFixedDLSSGMultiplier() - 1u,
				.autoMode = dynamic && !supported,
				.dynamic = dynamic && supported,
				.dynamicTargetFps = dynamic ? static_cast<float>(GetTargetFrameRate()) : 0.0f });
		}
	} else if (gameplay) {
		streamline->UpdateFSRFrameGenPacing(RenderGraph::Engine::Native::FrameLimiter::HoldsRate());
		streamline->CaptureFSRFrameGenState();
	}
	if (gameplay)
		streamline->QueueFrameGenInputs();
	else
		Streamline::NoteFrameGenSkip("the game is paused, or the main menu or a loading screen is open");
}

void Upscaling::AroundEndOfFrame(const std::function<void()>& a_effects)
{
	auto& upscaling = globals::features::upscaling;
	auto upscaleMethod = upscaling.FrameUpscaleMethod();

	// Keep markers, tagging and present on the same usable-window frame.
	const bool windowUsable = !Upscaling::IsWindowUnusable();

	// A frame whose schedule lacks the upscaler's passes draws as a suspended one: the display pair is sampled from the world.
	using Outcome = UpscalingPasses::Outcome;
	auto outcome = Outcome::NoSdk;
	if (IsSdkMethod(upscaleMethod)) {
		if (IsUpscalerSuspended())
			outcome = Outcome::Suspended;
		else if (!UpscalingPasses::Get().EvaluateScheduled())
			outcome = Outcome::NotScheduled;
		else
			outcome = upscaling.Upscale() ? Outcome::Upscaled : Outcome::Skipped;
	}
	if (outcome != Outcome::Upscaled)
		Streamline::NoteWorldWithoutUpscaler();
	if (outcome == Outcome::NotScheduled)
		NoteEvaluateLag();
	const bool filled = UpscalingPasses::Get().Run(outcome);
	if (outcome == Outcome::Upscaled || outcome == Outcome::Skipped)
		UpdateCameraData();
	// What draws after the display pair reads the display size.
	if (filled) {
		Snapshot::FrameCamera::OnPastUpscale();
		globals::state->RefreshBufferDim();
	}

	// As the post chain's description (PostChain::Read): a suspended upscaler suspends TAA too.
	Util::SetTemporal(upscaleMethod == UpscaleMethod::kTAA && !Upscaling::IsUpscalerSuspended());

	a_effects();

	// kFRAMEBUFFER holds the finished scene, before the UI.
	globals::features::screenshotFeature.SnapshotCleanSceneOnGraph();

	if (!windowUsable)
		Streamline::NoteFrameGenSkip("the game window is not the foreground window, or is minimized or being resized");
	else if (upscaling.IsFrameGenerationActive())
		upscaling.PrepareFrameGeneration();

	Util::SetTemporal(false);
}
