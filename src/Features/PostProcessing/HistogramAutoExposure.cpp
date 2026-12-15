#include "HistogramAutoExposure.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/Publication.h"

#include "Features/LinearLighting.h"
#include "Features/PostProcessing.h"
#include "I18n/I18n.h"
#include "Menu/MenuIcons.h"
#include "ShaderCache.h"
#include "State.h"
#include "Util.h"

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	HistogramAutoExposure::Settings,
	ExposureCompensation,
	AdaptationRange,
	AdaptArea,
	AdaptSpeed,
	PurkinjeStartEV,
	PurkinjeMaxEV,
	PurkinjeStrength)

bool HistogramAutoExposure::IsActive() const
{
	return enabled || (owner && owner->GetActivePhysicalCameraState());
}

float HistogramAutoExposure::GetPreExposure()
{
	for (size_t i = 0; i < preExposureReadback.size(); ++i) {
		if (!preExposureReadbackPending[i])
			continue;
		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (SUCCEEDED(globals::d3d::context->Map(preExposureReadback[i].get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped))) {
			const float luminance = *static_cast<const float*>(mapped.pData);
			if (preExposureReadbackFrames[i] >= preExposureCompletedFrame && std::isfinite(luminance) && luminance > 0.0f) {
				preExposureLuminance = luminance;
				preExposureCompletedFrame = preExposureReadbackFrames[i];
			}
			globals::d3d::context->Unmap(preExposureReadback[i].get(), 0);
			preExposureReadbackPending[i] = false;
		}
	}
	if (!IsActive())
		return 1.0f;
	const auto parameters = GetExposureParameters();
	return parameters.ExposureTarget * exp2(parameters.CompensationEV) /
	       std::clamp(preExposureLuminance, parameters.LuminanceRange.x, parameters.LuminanceRange.y);
}

HistogramAutoExposure::ExposureParameters HistogramAutoExposure::GetExposureParameters() const
{
	ExposureParameters parameters{
		.LuminanceRange = { exp2(settings.AdaptationRange.x - 3.0f), exp2(settings.AdaptationRange.y - 3.0f) },
		.CompensationEV = settings.ExposureCompensation,
	};
	if (const auto* cam = owner ? owner->GetActivePhysicalCameraState() : nullptr) {
		// With K = 12.5, a correctly metered scene has L = 0.125 * 2^EV100.
		// Saturation-based exposure maps it to 0.125 / 1.2, not to 18% reflectance.
		parameters.ExposureTarget = 0.125f / CinematicCamera::kExposureCalibration;
		parameters.ExposureAtISO100 = cam->ShutterTimeS / (cam->FNumber * cam->FNumber * CinematicCamera::kExposureCalibration);
		if (cam->Exposure == CinematicCamera::ExposureMode::AutoISO) {
			parameters.CompensationEV = cam->ExposureCompensationEV;
			const float targetLuminance = parameters.ExposureTarget * exp2(parameters.CompensationEV);
			const float minExposure = parameters.ExposureAtISO100 * cam->MinISO / 100.0f;
			const float maxExposure = parameters.ExposureAtISO100 * cam->MaxISO / 100.0f;
			parameters.LuminanceRange = float2{ targetLuminance / maxExposure, targetLuminance / minExposure };
		} else {
			parameters.CompensationEV = 0.0f;
			const float meteredLuminance = exp2(cam->EV100 - 3.0f);
			parameters.LuminanceRange = float2{ meteredLuminance, meteredLuminance };
		}
	}
	return parameters;
}

HistogramAutoExposure::AutoExposureCB HistogramAutoExposure::Constants(bool a_reset) const
{
	const auto parameters = GetExposureParameters();
	return {
		.AdaptArea = settings.AdaptArea,
		.AdaptationRange = parameters.LuminanceRange,
		// The render delta (wall clock between render frames, paused or not): the eye adapts per rendered frame, so a repeated
		// snapshot keeps adapting at the same speed and a dropped one does not jump.
		.AdaptLerp = a_reset ? 1.f : std::clamp(1.f - exp(-Snapshot::Render().delta * settings.AdaptSpeed), 0.f, 1.f),
		.ExposureCompensation = exp2(parameters.CompensationEV),
		.PurkinjeStartEV = settings.PurkinjeStartEV,
		.PurkinjeMaxEV = settings.PurkinjeMaxEV,
		.PurkinjeStrength = settings.PurkinjeStrength,
		.ExposureTarget = parameters.ExposureTarget,
	};
}

std::array<uint32_t, 2> HistogramAutoExposure::HistogramGroups(uint a_width, uint a_height)
{
	uint32_t dispatchX = ((a_width - 1) >> 5) + 1;
	uint32_t dispatchY = ((a_height - 1) >> 5) + 1;
	return { (dispatchX + 7) / 8, (dispatchY + 7) / 8 };
}

HistogramAutoExposure::Readbacks HistogramAutoExposure::WantedReadbacks() const
{
	const auto frame = static_cast<int64_t>(globals::state->frameCount);
	const bool ui = ImGui::GetCurrentContext() != nullptr;
	Readbacks wanted;
	wanted.histogram = histogramReadbackRequested && ui && histogramReadbackRequestFrame >= frame - 1;
	const bool exposure = ui && exposureReadbackRequestFrame >= 0 && exposureReadbackRequestFrame >= frame - 1;
	wanted.adaptation = wanted.histogram || exposure;
	return wanted;
}

void HistogramAutoExposure::DrawCameraExposureReadout()
{
	const auto* cam = owner ? owner->GetActivePhysicalCameraState() : nullptr;
	if (!cam)
		return;

	const auto parameters = GetExposureParameters();
	float iso = cam->ISO;
	if (cam->Exposure == CinematicCamera::ExposureMode::AutoISO) {
		exposureReadbackRequestFrame = static_cast<int64_t>(globals::state->frameCount);
		if (adaptationReadbackFrame < 0 || adaptationReadbackFrame < static_cast<int64_t>(globals::state->frameCount) - 1) {
			ImGui::TextDisabled("%s", T("feature.post_processing.cinematic_camera.metering", "Metering..."));
			return;
		}
		const float requestedISO = 100.0f * parameters.ExposureTarget * exp2(parameters.CompensationEV) /
		                           (std::max(adaptationValue, 1e-5f) * parameters.ExposureAtISO100);
		iso = std::clamp(requestedISO, cam->MinISO, cam->MaxISO);
		ImGui::Text(T("feature.post_processing.cinematic_camera.auto_iso_readout", "Metered ISO: %.0f (range %.0f - %.0f)"), iso, cam->MinISO, cam->MaxISO);
		if (requestedISO < cam->MinISO || requestedISO > cam->MaxISO) {
			ImGui::PushTextWrapPos(0.0f);
			ImGui::TextDisabled("%s", requestedISO < cam->MinISO ?
										  T("feature.post_processing.cinematic_camera.iso_at_minimum", "Minimum ISO reached: overexposed. Close the aperture or shorten the shutter time.") :
										  T("feature.post_processing.cinematic_camera.iso_at_maximum", "Maximum ISO reached: underexposed. Open the aperture, lengthen the shutter time or raise the ISO limit."));
			ImGui::PopTextWrapPos();
		}
	}
	const float exposure = parameters.ExposureAtISO100 * iso / 100.0f;
	const float cameraEV100 = cam->EV100 + log2(cam->ISO / iso);
	ImGui::Text(T("feature.post_processing.cinematic_camera.camera_ev100", "Camera Settings: %.2f EV100"), cameraEV100);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.cinematic_camera.ev100_hint", "EV100 = log2(f-number squared / shutter seconds * 100 / ISO). Exposure gain = 1 / (1.2 * 2^EV100), using saturation-based ISO and lens attenuation q = 0.65. Auto ISO meters scene luminance with K = 12.5; the metered value maps to 0.104167 before tone mapping. Requires Linear Lighting + PBR lighting units."));
	ImGui::Text(T("feature.post_processing.histogram_auto_exposure.final_global_exposure_ev", "Global Exposure Gain: %.6g (%+.2f stops)"), exposure, log2(exposure));
}

void HistogramAutoExposure::DrawSettings()
{
	const auto* cam = owner ? owner->GetActivePhysicalCameraState() : nullptr;
	if (cam) {
		DrawCameraControlledNote(T("feature.post_processing.histogram_auto_exposure.cinematic_controlled", "Exposure mode, compensation and limits are controlled by Cinematic Camera. The saved settings below apply again when it is disabled."));
		DrawCameraExposureReadout();
	}

	ImGui::SeparatorText(T("feature.post_processing.histogram_auto_exposure.section_exposure", "Exposure"));
	ImGui::BeginDisabled(cam != nullptr);
	ImGui::SliderFloat(T("feature.post_processing.histogram_auto_exposure.exposure_compensation", "Exposure Compensation"), &settings.ExposureCompensation, -5.f, 5.f, "%+.2f EV");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.histogram_auto_exposure.applying_additional_exposure_adjustment_to_the_image", "Applying additional exposure adjustment to the image."));
	ImGui::EndDisabled();

	ImGui::TextWrapped("%s", T("feature.post_processing.histogram_auto_exposure.ev100_units", "Scene EV100 = log2(luminance in cd/m2) + 3 (K = 12.5). 0 EV100 = 0.125 cd/m2. Uses the Physical Sky / Linear Lighting unit scale; other lights are not yet physically calibrated. Exposure compensation is a relative adjustment in stops."));

	ImGui::SliderFloat(T("feature.post_processing.histogram_auto_exposure.adaptation_speed", "Adaptation Speed"), &settings.AdaptSpeed, 0.1f, 5.f, "%.2f");
	ImGui::SliderFloat2(T("feature.post_processing.histogram_auto_exposure.focus_area", "Focus Area"), &settings.AdaptArea.x, 0.f, 1.f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.histogram_auto_exposure.specifies_the_proportion_of_the_area_width_height", "Specifies the proportion of the area [width, height] that auto exposure will adapt to."));

	ImGui::BeginDisabled(cam != nullptr);
	ImGui::SliderFloat2(T("feature.post_processing.histogram_auto_exposure.adaptation_range", "Adaptation Range"), &settings.AdaptationRange.x, -10.f, 21.f, "%.2f EV100");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text(
			T("feature.post_processing.histogram_auto_exposure.min_max_the_average_scene_luminance_will_be",
				"[Min, Max] The average scene luminance will be clamped between them when doing auto exposure. "
				"Turning up the minimum, for example, makes it adapt less to darkness and therefore prevents over-brightening of dark scenes."));
	ImGui::EndDisabled();

	ImGui::SeparatorText(T("feature.post_processing.histogram_auto_exposure.purkinje_effect", "Purkinje Effect"));
	Util::SettingHint(
		T("feature.post_processing.histogram_auto_exposure.the_purkinje_effect_simulates_the_blue_shift_of",
			"The Purkinje effect simulates the blue shift of human vision under low light.\n"
			"If you don't like the effect, you can set the strength to zero."),
		false);

	ImGui::SliderFloat(T("feature.post_processing.histogram_auto_exposure.max_strength", "Max Strength"), &settings.PurkinjeStrength, 0.f, 5.f, "%.2f");
	ImGui::SliderFloat(T("feature.post_processing.histogram_auto_exposure.fade_in_ev", "Fade In EV100"), &settings.PurkinjeStartEV, -10.f, 3.f, "%.2f EV100");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.histogram_auto_exposure.the_purkinje_effect_will_start_to_take_place", "The Purkinje effect will start to take place when the average scene luminance falls lower than this."));
	ImGui::SliderFloat(T("feature.post_processing.histogram_auto_exposure.max_effect_ev", "Max Effect EV100"), &settings.PurkinjeMaxEV, -7.f, 3.f, "%.2f EV100");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.histogram_auto_exposure.from_this_point_onward_the_purkinje_effect_remains", "From this point onward, the Purkinje effect remains the greatest."));
}

void HistogramAutoExposure::DrawDebugSection()
{
	Util::SectionCard card("##AutoExposureHistogram", ICON_TI_CHART_BAR, T("feature.post_processing.histogram_auto_exposure.histogram", "Histogram"));
	histogramReadbackRequested = true;
	histogramReadbackRequestFrame = static_cast<int64_t>(globals::state->frameCount);

	constexpr float kMinEV100 = -10.f;
	constexpr float kMaxEV100 = 21.f;
	constexpr int kHistogramBins = 256;
	constexpr int kFirstLuminanceBin = 1;
	constexpr int kLastLuminanceBin = kHistogramBins - 1;

	const float adaptedLum = std::max(adaptationValue, 1e-5f);
	const float adaptedEV100 = log2(adaptedLum) + 3.0f;
	const auto parameters = GetExposureParameters();
	const float compensationScale = exp2(parameters.CompensationEV);
	const float clampedAdaptedLum = std::clamp(adaptedLum, parameters.LuminanceRange.x, parameters.LuminanceRange.y);
	const float compensatedTargetLum = clampedAdaptedLum / compensationScale;
	const float compensatedTargetEV100 = log2(compensatedTargetLum) + 3.0f;
	const float finalExposure = parameters.ExposureTarget * compensationScale / clampedAdaptedLum;
	const float finalExposureEV = log2(finalExposure);

	ImGui::Text(T("feature.post_processing.histogram_auto_exposure.adapted_luminance_ev", "Adapted Luminance: %.6g cd/m2 (%.2f EV100)"), adaptedLum, adaptedEV100);
	ImGui::Text(T("feature.post_processing.histogram_auto_exposure.compensated_target_ev", "Exposure Target: %.6g cd/m2 (%.2f EV100)"), compensatedTargetLum, compensatedTargetEV100);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.histogram_auto_exposure.target_hint", "Scene luminance after adaptation limits and exposure compensation. It maps to 0.18 in standalone auto exposure, or 0.104167 with Cinematic Camera (K = 12.5, q = 0.65), before tone mapping. The exposure gain readout is log2(gain) in stops, not EV100."));
	ImGui::Text(T("feature.post_processing.histogram_auto_exposure.final_global_exposure_ev", "Global Exposure Gain: %.6g (%+.2f stops)"), finalExposure, finalExposureEV);

	float maxBin = 1.f;
	for (int i = 0; i < kHistogramBins; i++) {
		maxBin = std::max(maxBin, static_cast<float>(histogramData[i]));
	}

	ImGui::Text(T("feature.post_processing.histogram_auto_exposure.luminance_histogram_ev", "Luminance Histogram (%.0f - %.0f EV100)"), kMinEV100, kMaxEV100);
	const ImVec2 canvasPos = ImGui::GetCursorScreenPos();
	const ImVec2 canvasSize = ImVec2(ImGui::GetContentRegionAvail().x, 120.f);
	ImGui::InvisibleButton("##histogram_canvas", canvasSize);

	auto* drawList = ImGui::GetWindowDrawList();
	drawList->AddRectFilled(canvasPos, ImVec2(canvasPos.x + canvasSize.x, canvasPos.y + canvasSize.y), ImGui::GetColorU32(IM_COL32(18, 18, 18, 255)));
	drawList->AddRect(canvasPos, ImVec2(canvasPos.x + canvasSize.x, canvasPos.y + canvasSize.y), ImGui::GetColorU32(IM_COL32(80, 80, 80, 255)));

	const float binWidth = canvasSize.x / static_cast<float>(kHistogramBins);
	for (int i = 0; i < kHistogramBins; i++) {
		const float binValue = static_cast<float>(histogramData[i]);
		const float barHeight = canvasSize.y * std::clamp(binValue / maxBin, 0.f, 1.f);
		const float x0 = canvasPos.x + static_cast<float>(i) * binWidth;
		const float x1 = canvasPos.x + static_cast<float>(i + 1) * binWidth;
		const float y0 = canvasPos.y + canvasSize.y - barHeight;
		const ImU32 color = i == 0 ? IM_COL32(90, 90, 90, 180) : IM_COL32(90, 150, 220, 220);
		drawList->AddRectFilled(ImVec2(x0, y0), ImVec2(x1, canvasPos.y + canvasSize.y), ImGui::GetColorU32(color));
	}

	auto evToX = [&](float ev) {
		const float norm = std::clamp((ev - kMinEV100) / (kMaxEV100 - kMinEV100), 0.f, 1.f);
		const float bin = static_cast<float>(kFirstLuminanceBin) + norm * static_cast<float>(kLastLuminanceBin - kFirstLuminanceBin);
		return canvasPos.x + (bin + 0.5f) * binWidth;
	};

	auto drawMarker = [&](float ev, ImU32 color) {
		const float x = evToX(ev);
		drawList->AddLine(ImVec2(x, canvasPos.y), ImVec2(x, canvasPos.y + canvasSize.y), ImGui::GetColorU32(color), 2.f);
	};

	drawMarker(log2(parameters.LuminanceRange.x) + 3.0f, IM_COL32(255, 200, 0, 255));
	drawMarker(log2(parameters.LuminanceRange.y) + 3.0f, IM_COL32(255, 200, 0, 255));
	drawMarker(adaptedEV100, IM_COL32(0, 255, 0, 255));
	drawMarker(compensatedTargetEV100, IM_COL32(0, 220, 255, 255));

	if (ImGui::IsItemHovered()) {
		const float mouseX = ImGui::GetIO().MousePos.x;
		const int bin = std::clamp(static_cast<int>((mouseX - canvasPos.x) / binWidth), 0, kHistogramBins - 1);
		ImGui::BeginTooltip();
		if (bin == 0) {
			ImGui::TextUnformatted(T("feature.post_processing.histogram_auto_exposure.bin_0_below_luminance_threshold", "Bin 0: below luminance threshold"));
		} else {
			const float histogramPos = static_cast<float>(bin - kFirstLuminanceBin) / static_cast<float>(kLastLuminanceBin - kFirstLuminanceBin);
			const float ev = histogramPos * (kMaxEV100 - kMinEV100) + kMinEV100;
			ImGui::Text(T("feature.post_processing.histogram_auto_exposure.bin", "Bin: %d"), bin);
			ImGui::Text(T("feature.post_processing.histogram_auto_exposure.luminance", "Luminance: %.6g cd/m2"), exp2(ev - 3.0f));
			ImGui::Text(T("feature.post_processing.histogram_auto_exposure.ev", "EV100: %.2f"), ev);
		}
		ImGui::Text(T("feature.post_processing.histogram_auto_exposure.samples", "Samples: %u"), histogramData[bin]);
		ImGui::EndTooltip();
	}

	ImGui::TextColored(ImVec4(0, 1, 0, 1), T("feature.post_processing.histogram_auto_exposure.green_adapted_ev", "Green: Adapted EV100"));
	ImGui::SameLine();
	ImGui::TextColored(ImVec4(0, 0.86f, 1, 1), T("feature.post_processing.histogram_auto_exposure.cyan_compensation_target", "Cyan: Compensation Target"));
	ImGui::SameLine();
	ImGui::TextColored(ImVec4(1, 0.8f, 0, 1), T("feature.post_processing.histogram_auto_exposure.yellow_adaptation_range", "Yellow: Adaptation Range"));
}

void HistogramAutoExposure::RestoreDefaultSettings()
{
	settings = {};
}

void HistogramAutoExposure::LoadSettings(json& o_json)
{
	settings = o_json;
}

void HistogramAutoExposure::SaveSettings(json& o_json)
{
	o_json = settings;
}

void HistogramAutoExposure::SetupResources()
{
	resetAdaptation = true;
	preExposureReadbackPending.fill(false);
	preExposureCompletedFrame = 0;
	preExposureLuminance = 0.18f;
	adaptationReadbackFrame = -1;
	logger::debug("Creating buffers...");
	{
		autoExposureCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<AutoExposureCB>());

		histogramSB = std::make_unique<StructuredBuffer>(StructuredBufferDesc<uint>(256u, false), 256);
		histogramSB->CreateUAV();

		adaptationSB = std::make_unique<StructuredBuffer>(StructuredBufferDesc<float>(1u, false), 1);
		adaptationSB->CreateSRV();
		adaptationSB->CreateUAV();
	}

	// Create staging buffers for histogram readback
	{
		auto device = globals::d3d::device;

		D3D11_BUFFER_DESC stagingDesc{};
		stagingDesc.ByteWidth = sizeof(uint32_t) * 256;
		stagingDesc.Usage = D3D11_USAGE_STAGING;
		stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		stagingDesc.StructureByteStride = sizeof(uint32_t);
		stagingDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		device->CreateBuffer(&stagingDesc, nullptr, histogramStagingBuffer.put());

		D3D11_BUFFER_DESC adaptDesc{};
		adaptDesc.ByteWidth = sizeof(float);
		adaptDesc.Usage = D3D11_USAGE_STAGING;
		adaptDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		adaptDesc.StructureByteStride = sizeof(float);
		adaptDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		device->CreateBuffer(&adaptDesc, nullptr, adaptationStagingBuffer.put());
		for (size_t i = 0; i < preExposureReadback.size(); ++i) {
			preExposureReadback[i] = nullptr;
			DX::ThrowIfFailed(device->CreateBuffer(&adaptDesc, nullptr, preExposureReadback[i].put()));
			Util::SetResourceName(preExposureReadback[i].get(), "PostProcessing::PreExposureReadback%zu", i);
		}
	}

	CompileComputeShaders();
}

void HistogramAutoExposure::ClearShaderCache()
{
	resetAdaptation = true;
	adaptationReadbackFrame = -1;
	BumpShaderGeneration();
	const auto shaderPtrs = std::array{
		&histogramCS, &histogramAvgCS
	};

	{
		std::lock_guard lock(shaderMutex);
		for (auto shader : shaderPtrs)
			if ((*shader)) {
				(*shader)->Release();
				shader->detach();
			}
	}

	globals::shaderCache->ReloadShaderSources();
	CompileComputeShaders();
}

void HistogramAutoExposure::CompileComputeShaders()
{
	const std::vector<ComputeShaderCompileInfo> shaderInfos = {
		{ &histogramCS, "histogram.cs.hlsl", {}, "CS_Histogram" },
		{ &histogramAvgCS, "histogram.cs.hlsl", {}, "CS_Average" },
	};

	CompileComputeShadersAsync(L"Data\\Shaders\\PostProcessing\\HistogramAutoExposure", shaderInfos);
}

void HistogramAutoExposure::Draw(TextureInfo& inout_tex)
{
	auto context = globals::d3d::context;
	auto state = globals::state;

	if (!AllShadersReady({ &histogramCS, &histogramAvgCS }))
		return;

	const AutoExposureCB cbData = Constants(resetAdaptation);
	autoExposureCB->Update(cbData);

	std::array<ID3D11ShaderResourceView*, 2> srvs = { nullptr };
	std::array<ID3D11UnorderedAccessView*, 2> uavs = { nullptr };
	ID3D11Buffer* cb = autoExposureCB->CB();

	auto resetViews = [&]() {
		srvs.fill(nullptr);
		uavs.fill(nullptr);

		context->CSSetShaderResources(0, (uint)srvs.size(), srvs.data());
		context->CSSetUnorderedAccessViews(0, (uint)uavs.size(), uavs.data(), nullptr);
	};

	context->CSSetConstantBuffers(1, 1, &cb);
	globals::profiler->BeginPass("PostProcessing::HistogramAutoExposure");
	state->BeginPerfEvent("Histogram Auto Exposure");

	const auto wanted = WantedReadbacks();
	const bool histogramReadbackActive = wanted.histogram;
	if (!histogramReadbackActive)
		histogramReadbackRequested = false;
	const bool adaptationReadbackActive = wanted.adaptation;

	{
		state->BeginPerfEvent("Calculate Histogram");
		srvs[0] = inout_tex.srv;
		uavs[0] = histogramSB->UAV();
		uavs[1] = adaptationSB->UAV();

		context->CSSetShaderResources(0, (UINT)srvs.size(), srvs.data());
		context->CSSetUnorderedAccessViews(0, (UINT)uavs.size(), uavs.data(), nullptr);

		// Calculate histogram
		context->CSSetShader(histogramCS.get(), nullptr, 0);
		D3D11_TEXTURE2D_DESC desc;
		inout_tex.tex->GetDesc(&desc);
		const auto groups = HistogramGroups(desc.Width, desc.Height);
		context->Dispatch(groups[0], groups[1], 1);

		if (histogramReadbackActive && histogramStagingBuffer) {
			uavs.fill(nullptr);
			context->CSSetUnorderedAccessViews(0, (UINT)uavs.size(), uavs.data(), nullptr);

			ID3D11Resource* histResource = nullptr;
			histogramSB->UAV()->GetResource(&histResource);
			context->CopyResource(histogramStagingBuffer.get(), histResource);
			histResource->Release();

			uavs[0] = histogramSB->UAV();
			uavs[1] = adaptationSB->UAV();
			context->CSSetUnorderedAccessViews(0, (UINT)uavs.size(), uavs.data(), nullptr);
		}

		// Calculate average
		context->CSSetShader(histogramAvgCS.get(), nullptr, 0);
		context->Dispatch(1, 1, 1);
		resetAdaptation = false;
		state->EndPerfEvent();
	}

	// Clean up
	resetViews();
	cb = nullptr;
	context->CSSetConstantBuffers(1, 1, &cb);
	context->CSSetShader(nullptr, nullptr, 0);

	// NOTE: We intentionally do NOT modify inout_tex here.
	// The adaptation result is stored in adaptationSB and will be consumed
	// by the Composite pass which applies exposure before color grading.
	state->EndPerfEvent();
	globals::profiler->EndPass();

	// Readback histogram and adaptation data when the histogram panel is open.
	// Queue metering for a later frame. GetPreExposure never waits for the GPU.
	if (globals::features::linearLighting.IsLinearLightingActive()) {
		for (size_t i = 0; i < preExposureReadback.size(); ++i) {
			if (preExposureReadbackPending[i])
				continue;
			winrt::com_ptr<ID3D11Resource> resource;
			adaptationSB->SRV()->GetResource(resource.put());
			context->CopyResource(preExposureReadback[i].get(), resource.get());
			preExposureReadbackPending[i] = true;
			preExposureReadbackFrames[i] = state->frameCount;
			break;
		}
	}
	// histogramStagingBuffer was copied before CS_Average cleared the GPU histogram.
	if (histogramReadbackActive && histogramStagingBuffer) {
		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (SUCCEEDED(context->Map(histogramStagingBuffer.get(), 0, D3D11_MAP_READ, 0, &mapped))) {
			memcpy(histogramData.data(), mapped.pData, sizeof(uint32_t) * 256);
			context->Unmap(histogramStagingBuffer.get(), 0);
		}
	}
	if (adaptationReadbackActive && adaptationStagingBuffer) {
		ID3D11Resource* adaptResource = nullptr;
		adaptationSB->SRV()->GetResource(&adaptResource);
		context->CopyResource(adaptationStagingBuffer.get(), adaptResource);
		adaptResource->Release();

		D3D11_MAPPED_SUBRESOURCE adaptMapped{};
		if (SUCCEEDED(context->Map(adaptationStagingBuffer.get(), 0, D3D11_MAP_READ, 0, &adaptMapped))) {
			adaptationValue = *reinterpret_cast<float*>(adaptMapped.pData);
			adaptationReadbackFrame = static_cast<int64_t>(globals::state->frameCount);
			context->Unmap(adaptationStagingBuffer.get(), 0);
		}
	}
}
