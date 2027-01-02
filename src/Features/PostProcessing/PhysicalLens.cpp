#include "PhysicalLens.h"
#include "Snapshot/Publication.h"

#include "Features/PostProcessing.h"
#include "State.h"
#include "Util.h"

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(PhysicalLens::Settings,
	LensPreset, MaxSources, Intensity, ThresholdEV, FNumber, ApertureBlades, ApertureRotation, Coating, FocusDistanceM, ZoomPosition, ImageEffects, Diffraction, StarburstSize, StarburstIntensity, DirtOpacity, DirtDensity, DirtSize, ScratchLength, ScratchSpread, SurfaceScatter, GhostDiffraction, AlignmentVariation)

PhysicalLens::PhysicalLens()
{
	CS_BIND_SETTINGS("PostProcessing.PhysicalLens", settings, Intensity, ImageEffects, Diffraction);
}

void PhysicalLens::SanitizeSettings()
{
	settings.LensPreset = std::clamp(settings.LensPreset, 0, int(LensPresetCount) - 1);
	settings.MaxSources = std::clamp(settings.MaxSources, 1, (int)SourceCount);
	if (settings.ApertureBlades != 0)
		settings.ApertureBlades = std::clamp(settings.ApertureBlades, 3, 16);
	const auto finite = [](float v, float fallback, float lo, float hi) { return std::isfinite(v) ? std::clamp(v, lo, hi) : fallback; };
	settings.Intensity = finite(settings.Intensity, 1.f, 0.f, 64.f);
	settings.ThresholdEV = finite(settings.ThresholdEV, 3.f, -7.f, 23.f);
	settings.FNumber = finite(settings.FNumber, 5.6f, (settings.LensPreset == 5 ? 2.91f : PhysicalLensOptics::GetPrescription(settings.LensPreset).minimumFNumber), 22.f);
	settings.ApertureRotation = finite(settings.ApertureRotation, 0.f, -180.f, 180.f);
	settings.Coating = finite(settings.Coating, 1.f, 0.f, 1.f);
	settings.StarburstSize = finite(settings.StarburstSize, 10.f, .1f, 32.f);
	settings.StarburstIntensity = finite(settings.StarburstIntensity, .02f, 0.f, 64.f);
	settings.DirtOpacity = finite(settings.DirtOpacity, 1.f, 0.f, 1.f);
	settings.DirtDensity = finite(settings.DirtDensity, 1.f, 0.f, 2.f);
	settings.DirtSize = finite(settings.DirtSize, 1.f, .25f, 3.f);
	settings.ScratchLength = finite(settings.ScratchLength, 1.f, .25f, 2.f);
	settings.ScratchSpread = finite(settings.ScratchSpread, 180.f, 0.f, 180.f);
	settings.SurfaceScatter = finite(settings.SurfaceScatter, .25f, 0.f, 1.f);
	settings.GhostDiffraction = finite(settings.GhostDiffraction, .6f, 0.f, 1.f);
	settings.AlignmentVariation = finite(settings.AlignmentVariation, .2f, 0.f, 1.f);
	settings.ZoomPosition = finite(settings.ZoomPosition, 0.f, 0.f, 1.f);
	constexpr float minimumFocus[] = { .5f, .4f, .85f, .7f, .5f, .5f };
	settings.FocusDistanceM = settings.FocusDistanceM == 0 ? 0 : finite(settings.FocusDistanceM, 0.f, minimumFocus[settings.LensPreset], 1000.f);
}

void PhysicalLens::LoadSettings(json& value)
{
	settings = value;
	SanitizeSettings();
}

void PhysicalLens::SaveSettings(json& value) { value = settings; }

PhysicalLens::FocalLengthRange PhysicalLens::GetPresetFocalLengthRange(int preset)
{
	switch (preset) {
	case 2:
		return { false, 85.0f, 85.0f };
	case 3:
		return { false, 35.0f, 35.0f };
	case 5:
		return { true, 24.0f, 70.0f };
	case 0:
	case 1:
	case 4:
	default:
		return { false, 50.0f, 50.0f };
	}
}

void PhysicalLens::DrawLensPresetCombo()
{
	const char* presets[] = {
		T("feature.post_processing.physical_lens.master_prime", "ARRI / Zeiss Master Prime 50 mm T1.3"),
		T("feature.post_processing.physical_lens.sigma_art", "Sigma 50 mm F1.4 DG HSM Art"),
		T("feature.post_processing.physical_lens.canon_rf85", "Canon RF 85 mm F1.2 L USM"),
		T("feature.post_processing.physical_lens.summilux35", "Leica Summilux-M 35 mm F1.4 Aspherical"),
		T("feature.post_processing.physical_lens.planar50", "Sony / Zeiss Planar T* FE 50 mm F1.4 ZA"),
		T("feature.post_processing.physical_lens.canon_zoom", "Canon RF 24-70 mm F2.8")
	};
	static_assert(std::size(presets) == LensPresetCount);
	ImGui::Combo(T("feature.post_processing.physical_lens.lens", "Lens Preset"), &settings.LensPreset, presets, (int)LensPresetCount);
}

void PhysicalLens::DrawSettings()
{
	const auto* camera = owner ? owner->GetActivePhysicalCameraState() : nullptr;
	if (camera) {
		ImGui::TextDisabled("%s", T("feature.post_processing.controlled_by_cinematic_camera", "Lens and focus are currently controlled by Cinematic Camera."));
		ImGui::Text(T("feature.post_processing.physical_lens.camera_readout", "%.1f mm | f/%.2f | Gate %.2f mm | %d blades"),
			camera->FocalLengthMM, camera->FNumber, camera->EffectiveSensorWidthMM, camera->ApertureBladeCount);
		ImGui::Text(T("feature.post_processing.physical_lens.camera_focus", "Resolved focus: %.2f m"), resolvedFocusM);
		if (auto tooltip = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T("feature.post_processing.physical_lens.camera_focus_hint", "Uses the depth-of-field focus result when available, including focus transitions. Otherwise the camera focus point is sampled independently. Lens focus follows by a few frames."));
		ImGui::TextWrapped("%s", T("feature.post_processing.physical_lens.equivalent_zoom", "Focal lengths outside the lens preset's range use equivalent zoom. The camera controls framing, aperture and filmback."));
		if (!configurationValid)
			ImGui::TextWrapped("%s", T("feature.post_processing.physical_lens.focus_unavailable", "This lens cannot focus at the current distance. Increase the focus distance or reduce the focal length."));
	}
	DrawLensPresetCombo();
	Util::Checkbox(T("feature.post_processing.physical_lens.image_effects", "Lens Distortion, Vignetting and Color"), settings.ImageEffects);
	if (auto tooltip = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.physical_lens.image_effects_hint", "Adds lens distortion, darkened corners and color fringing. Scene framing stays fixed; depth of field is unchanged."));
	Util::Checkbox(T("feature.post_processing.physical_lens.diffraction", "Diffraction Starburst"), settings.Diffraction);
	if (auto tooltip = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.physical_lens.diffraction_hint", "Adds starbursts around bright lights. Aperture shape controls the rays; higher F-Numbers make the pattern larger and fainter."));
	ImGui::SliderFloat(T("feature.post_processing.physical_lens.starburst_size", "Starburst Size"), &settings.StarburstSize, .1f, 32.f, "%.2f", ImGuiSliderFlags_Logarithmic);
	if (auto tooltip = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.physical_lens.starburst_size_hint", "Controls how far the starburst extends. Larger values spread the same light over a wider area."));
	ImGui::SliderFloat(T("feature.post_processing.physical_lens.starburst_intensity", "Starburst Intensity"), &settings.StarburstIntensity, 0.f, 64.f, "%.3f", ImGuiSliderFlags_Logarithmic);
	if (auto tooltip = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.physical_lens.starburst_intensity_hint", "Controls starburst brightness independently of ghosts. Set to zero to remove the starburst."));
	ImGui::SliderFloat(T("feature.post_processing.physical_lens.dirt_opacity", "Dirt Strength"), &settings.DirtOpacity, 0.f, 1.f, "%.2f");
	if (auto tooltip = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.physical_lens.dirt_opacity_hint", "Makes dust and scratch diffraction more visible. Zero produces a clean starburst."));
	ImGui::SliderFloat(T("feature.post_processing.physical_lens.dirt_density", "Dirt Density"), &settings.DirtDensity, 0.f, 2.f, "%.2f");
	if (auto tooltip = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.physical_lens.dirt_density_hint", "Higher values add more dust and scratches, creating denser fine rays and colored speckles."));
	ImGui::SliderFloat(T("feature.post_processing.physical_lens.dirt_size", "Particle Size"), &settings.DirtSize, .25f, 3.f, "%.2f");
	if (auto tooltip = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.physical_lens.dirt_size_hint", "Changes dust particle size and scratch thickness, altering the spread and texture of the scattered light."));
	ImGui::SliderFloat(T("feature.post_processing.physical_lens.scratch_length", "Scratch Length"), &settings.ScratchLength, .25f, 2.f, "%.2f");
	if (auto tooltip = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.physical_lens.scratch_length_hint", "Longer scratches produce narrower streaks; shorter scratches spread their light more broadly."));
	ImGui::SliderFloat(T("feature.post_processing.physical_lens.scratch_spread", "Scratch Orientation Spread"), &settings.ScratchSpread, 0.f, 180.f, "%.0f deg");
	if (auto tooltip = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.physical_lens.scratch_spread_hint", "Low values group scratch streaks around a shared direction. 180 degrees spreads them in all directions. Aperture Rotation turns the shared direction."));
	ImGui::SliderFloat(T("feature.post_processing.physical_lens.surface_scatter", "Ghost Texture Strength"), &settings.SurfaceScatter, 0.f, 1.f, "%.2f");
	if (auto tooltip = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.physical_lens.surface_scatter_hint", "Adds irregular fine detail inside ghosts. Higher values make the texture more visible."));
	ImGui::SliderFloat(T("feature.post_processing.physical_lens.ghost_diffraction", "Ghost Edge Diffraction"), &settings.GhostDiffraction, 0.f, 1.f, "%.2f");
	if (auto tooltip = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.physical_lens.ghost_diffraction_hint", "Adds colored fringes and fine ripples to ghost edges. Larger light sources produce smoother patterns. Zero gives clean geometric edges."));
	ImGui::SliderFloat(T("feature.post_processing.physical_lens.alignment", "Ghost Asymmetry"), &settings.AlignmentVariation, 0.f, 1.f, "%.2f");
	if (auto tooltip = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.physical_lens.alignment_hint", "Offsets individual ghosts for a less symmetrical arrangement. Zero restores a centered arrangement."));
	if (!camera) {
		bool infiniteFocus = settings.FocusDistanceM == 0;
		if (ImGui::Checkbox(T("feature.post_processing.physical_lens.infinity", "Focus at Infinity"), &infiniteFocus))
			settings.FocusDistanceM = infiniteFocus ? 0.f : 10.f;
		if (!infiniteFocus) {
			constexpr float minimumFocus[] = { .5f, .4f, .85f, .7f, .5f, .5f };
			ImGui::SliderFloat(T("feature.post_processing.physical_lens.focus", "Lens Focus Distance"), &settings.FocusDistanceM, minimumFocus[settings.LensPreset], 1000.f, "%.2f m", ImGuiSliderFlags_Logarithmic);
			if (auto tooltip = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(T("feature.post_processing.physical_lens.focus_hint", "Changes ghost size and shape for the chosen focus distance. Scene sharpness stays unchanged."));
		}
		if (settings.LensPreset == 5) {
			ImGui::SliderFloat(T("feature.post_processing.physical_lens.zoom", "Zoom Position (Wide to Tele)"), &settings.ZoomPosition, 0.f, 1.f, "%.3f");
			if (auto tooltip = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(T("feature.post_processing.physical_lens.zoom_hint", "Changes the lens flare appearance from wide-angle to telephoto. Scene framing stays fixed."));
		}
	}
	Util::SliderFloat(T("feature.post_processing.physical_lens.intensity", "Ghost Intensity"), settings.Intensity, 0.f, 64.f, "%.2f");
	if (auto tooltip = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.physical_lens.intensity_hint", "Controls ghost brightness independently of the starburst."));
	ImGui::SliderInt(T("feature.post_processing.physical_lens.max_sources", "Maximum Highlight Sources"), &settings.MaxSources, 1, (int)SourceCount);
	if (auto tooltip = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.physical_lens.sources_hint", "Limits how many highlights can produce lens effects at once. Higher values may increase rendering cost."));
	ImGui::SliderFloat(T("feature.post_processing.physical_lens.threshold", "Threshold (EV above middle gray)"), &settings.ThresholdEV, -7.f, 23.f, "%.2f EV");
	if (auto tooltip = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.physical_lens.threshold_hint", "Minimum highlight brightness relative to scene exposure. Raise it to restrict the effect to brighter lights; lower it to include more highlights."));
	if (!camera) {
		ImGui::SliderFloat(T("feature.post_processing.physical_lens.f_number", "F-Number"), &settings.FNumber, (settings.LensPreset == 5 ? 2.91f : PhysicalLensOptics::GetPrescription(settings.LensPreset).minimumFNumber), 22.f, "f/%.1f");
		if (auto tooltip = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T("feature.post_processing.physical_lens.f_number_hint", "Higher values close the aperture, changing ghost shapes and producing larger, fainter starbursts."));
		bool presetAperture = settings.ApertureBlades == 0;
		if (ImGui::Checkbox(T("feature.post_processing.physical_lens.preset_aperture", "Use Lens Preset Aperture"), &presetAperture))
			settings.ApertureBlades = presetAperture ? 0 : int(ApertureBladeCount());
		if (auto tooltip = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T("feature.post_processing.physical_lens.preset_aperture_hint", "Uses the selected lens preset's blade count. Turn off to choose your own blade count."));
		int blades = int(ApertureBladeCount());
		if (ImGui::SliderInt(T("feature.post_processing.physical_lens.blades", "Aperture Blades"), &blades, 3, 16))
			settings.ApertureBlades = blades;
		ImGui::SliderFloat(T("feature.post_processing.physical_lens.rotation", "Aperture Rotation"), &settings.ApertureRotation, -180.f, 180.f, "%.1f deg");
	}
	ImGui::SliderFloat(T("feature.post_processing.physical_lens.coating", "Coating Coverage"), &settings.Coating, 0.f, 1.f, "%.2f");
	if (auto tooltip = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.physical_lens.coating_hint", "Adjusts how strongly lens coatings affect ghost brightness and color."));
}

PhysicalLensImaging::GPUParameters PhysicalLens::OpticalParameters() const
{
	auto data = PhysicalLensImaging::UploadParameters(PhysicalLensImaging::Reverse(cachedImagingModel), 0,
		optical.blades, DirectX::XMConvertToRadians(optical.rotation), settings.Coating);
	data.bladeCurvature = BladeCurvature();
	return data;
}

PhysicalLens::FocusInputs PhysicalLens::FocusInputsFor(const CinematicCamera::PhysicalCameraState& camera, bool reset)
{
	// The focus points come from the adopted snapshot.
	const auto* block = Snapshot::CurrentBlock<PostProcessing::Block>();
	const auto focus = CinematicCamera::FocusResolver::Resolve(camera, block ? block->cameraTarget : std::nullopt, block ? block->player : std::nullopt);
	return { focus.uv, focus.manualM * .001f, camera.TransitionSpeed, focus.automatic, reset };
}

std::pair<PhysicalLensImaging::GPUParameters, PhysicalLensImaging::CameraTableParameters> PhysicalLens::CameraMapping(float aspect) const
{
	return { OpticalParameters(), PhysicalLensImaging::CameraTable(cachedImagingModel, projectionFocal, aspect,
									  optical.focusM > 0 ? optical.focusM * 1000.0 : PhysicalLensImaging::Infinity) };
}

PhysicalLens::DiffractionInputs PhysicalLens::DiffractionFor(unsigned width, unsigned height, bool a_mapped) const
{
	DiffractionInputs inputs;
	inputs.optics = OpticalParameters();
	inputs.table = PhysicalLensImaging::CameraTable(cachedImagingModel, projectionFocal, float(width) / height, optical.focusM > 0 ? optical.focusM * 1000.0 : PhysicalLensImaging::Infinity);
	// Resolve fine dirt on a 512-sample pupil within the existing 1024 FFT.
	// DiffractionTable adjusts the Fourier step, preserving the optical scale.
	auto& sampling = inputs.sampling;
	sampling = PhysicalLensImaging::DiffractionTable(inputs.table, width, height, optical.fNumber, settings.StarburstSize, settings.StarburstIntensity, 512u);
	// The camera aperture is equal-area; FFT coordinates span its outer radius.
	if (optical.linked)
		for (auto& band : sampling.sampling)
			for (auto& value : band) value /= cameraApertureExtent;
	sampling.enabled = a_mapped ? 2.f : 1.f;
	sampling.surface = { settings.SurfaceScatter, float(settings.LensPreset + 1), float((optical.linked ? optical.focalMM : cachedImagingModel.focalLength) / (2 * optical.fNumber) * cameraApertureExtent), settings.DirtOpacity };
	sampling.pupilDirt = { settings.DirtDensity, settings.DirtSize, settings.ScratchLength, DirectX::XMConvertToRadians(settings.ScratchSpread) };
	return inputs;
}

PhysicalLensImaging::DiffractionParameters PhysicalLens::DiffractionCacheKey(PhysicalLensImaging::DiffractionParameters a_sampling)
{
	// Source gain and unused legacy surface fields do not change the real-pupil FFT.
	a_sampling.starburst[1] = 0;
	a_sampling.surface[0] = a_sampling.surface[2] = 0;
	a_sampling.enabled = 0;
	return a_sampling;
}

PhysicalLensGhostWave::Parameters PhysicalLens::GhostWaveFor() const
{
	PhysicalLensGhostWave::Parameters data;
	data.aperture = { float(optical.blades), BladeCurvature(),
		DirectX::XMConvertToRadians(optical.rotation), optical.fNumber };
	data.surface = { settings.SurfaceScatter, float((optical.linked ? optical.focalMM : cachedImagingModel.focalLength) / (2 * optical.fNumber) * cameraApertureExtent), float(settings.LensPreset + 1), 0 };
	return data;
}

bool PhysicalLens::PrepareOptics(float aspect, const CinematicCamera::PhysicalCameraState* camera, float cameraFocusM)
{
	optical = { settings.FNumber, settings.FocusDistanceM, settings.ApertureRotation, 0, 0, 0, ApertureBladeCount(), false };
	if (camera) {
		optical = { camera->FNumber, cameraFocusM, camera->ApertureBladeRotationDeg,
			camera->ApertureRoundness, camera->FocalLengthMM, camera->EffectiveSensorWidthMM,
			unsigned(camera->ApertureBladeCount), true };
	}
	if (!configurationValid || cachedPreset != settings.LensPreset || cachedFNumber != optical.fNumber || cachedFocusDistance != optical.focusM || cachedZoom != settings.ZoomPosition || cachedCoating != settings.Coating || cachedFocalMM != optical.focalMM || cachedLinked != optical.linked ||
		(optical.linked && (cachedCameraBladeCount != optical.blades || cachedCameraRoundness != optical.roundness))) {
		const double focusMM = optical.focusM > 0 ? optical.focusM * 1000.0 : PhysicalLensImaging::Infinity;
		PhysicalLensImaging::Model imagingModel;
		double nextProjectionFocal = 0;
		float apertureExtent = cameraApertureExtent;
		bool configured;
		if (optical.linked) {
			auto cameraInfinity = cachedCameraInfinity;
			if (!cachedLinked || cachedPreset != settings.LensPreset || cachedFocalMM != optical.focalMM || cachedFNumber != optical.fNumber) {
				if (!PhysicalLensImaging::CameraInfinity(settings.LensPreset, optical.focalMM, optical.fNumber, cameraInfinity)) {
					configurationValid = false;
					return false;
				}
			}
			if (!cachedLinked || cachedCameraBladeCount != optical.blades || cachedCameraRoundness != optical.roundness)
				apertureExtent = float(PhysicalLensImaging::CameraApertureExtent(optical.blades, optical.roundness));
			configured = PhysicalLensImaging::FocusCamera(cameraInfinity, optical.fNumber, focusMM,
				apertureExtent, imagingModel, nextProjectionFocal);
			if (configured)
				cachedCameraInfinity = std::move(cameraInfinity);
		} else {
			apertureExtent = 1;
			configured = PhysicalLensImaging::Configure(settings.LensPreset, optical.fNumber, settings.ZoomPosition, focusMM, imagingModel, nextProjectionFocal);
		}
		configurationValid = configured;
		if (!configured)
			return false;
		cachedImagingModel = std::move(imagingModel);
		projectionFocal = nextProjectionFocal;
		cameraApertureExtent = apertureExtent;
		cachedLens = PhysicalLensImaging::GhostModel(cachedImagingModel, projectionFocal);
		ghostPaths.assign(PhysicalLensOptics::MaxPaths, {});
		cachedPathCount = 0;
		for (unsigned back = 1; back < cachedLens.count; ++back)
			for (unsigned front = 0; front < back; ++front)
				if (!cachedLens.interfaces[back].stop && !cachedLens.interfaces[front].stop)
					ghostPaths[cachedPathCount++] = PhysicalLensOptics::BuildPath(cachedLens, back, front, settings.Coating);
		ghostPathsVersion = ++lastGhostPathsVersion;
		cachedPreset = settings.LensPreset;
		cachedFNumber = optical.fNumber;
		cachedFocusDistance = optical.focusM;
		cachedZoom = settings.ZoomPosition;
		cachedCoating = settings.Coating;
		cachedFocalMM = optical.focalMM;
		cachedLinked = optical.linked;
		cachedCameraBladeCount = optical.blades;
		cachedCameraRoundness = optical.roundness;
	}
	if (optical.linked) {
		cachedImagingModel.gateWidth = optical.gateWidthMM;
		cachedImagingModel.gateHeight = optical.gateWidthMM / aspect;
	}
	return true;
}

PhysicalLens::Parameters PhysicalLens::FlareParameters(unsigned width, unsigned height, unsigned outputWidth, unsigned outputHeight, bool autoExposure, float manualExposure) const
{
	const auto& lens = cachedLens;
	Parameters data{};
	data.width = width;
	data.height = height;
	data.surfaceCount = lens.count;
	data.surfaces = lens.interfaces;
	data.pathCount = cachedPathCount;
	const auto& prescription = cachedImagingModel;
	// Central crop of the lens's actual format. Screen UV maps onto this virtual
	// cinema/still camera; game FOV no longer invents a different sensor each frame.
	data.sensorWidth = float(std::min(prescription.gateWidth, prescription.gateHeight * data.width / data.height));
	data.sensorHeight = data.sensorWidth * data.height / data.width;
	data.sensorZ = lens.sensorZ;
	data.focalLength = lens.focalLength;
	// The input is an already formed image. Normalize ghost flux to the direct
	// pupil at the selected f-number, not to a permanently wide-open lens.
	data.pupilRadius = lens.pupilRadius;
	data.intensity = settings.Intensity * cameraApertureExtent * cameraApertureExtent;
	data.ghostDiffraction = settings.GhostDiffraction;
	data.fNumber = optical.fNumber;
	data.reserved = 1;
	data.cutoffRelease = std::exp(-2.44932f * std::clamp(Snapshot::VisualDelta(), 0.f, .25f));
	data.alignmentVariation = settings.AlignmentVariation;
	data.lensSeed = float(settings.LensPreset + 1);
	data.maxSources = settings.MaxSources;
	data.threshold = .18f * std::exp2(settings.ThresholdEV);
	data.coating = settings.Coating;
	data.blades = optical.blades;
	// Fixed blade curvature in millimetres: relative rounding falls as the iris
	// closes. Mechanical blade geometry is an estimate, not patent lens data.
	data.bladeCurvature = BladeCurvature();
	data.rotation = DirectX::XMConvertToRadians(optical.rotation);
	data.outputWidth = (float)outputWidth;
	data.outputHeight = (float)outputHeight;
	data.exposureDecode = 1.f / globals::state->preExposure;
	data.autoExposure = autoExposure ? 1.f : 0.f;
	data.manualExposure = manualExposure;
	return data;
}
