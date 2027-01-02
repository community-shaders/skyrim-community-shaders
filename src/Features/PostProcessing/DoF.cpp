#include "DoF.h"

#include "CSEditor/SceneManager/SceneWidgetInterceptor.h"

#include "Features/PostProcessing.h"
#include "Menu.h"
#include "State.h"
#include "Util.h"

#include <cstdio>

#include "I18n/I18n.h"
#include "Menu/MenuIcons.h"
#include "Utils/DebugView.h"

namespace
{
	constexpr float RaceMenuFocalLengthMM = 18.0f;
}

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	DoF::Settings,
	AutoFocus,
	TransitionSpeed,
	FocusCoord,
	ManualFocusPlane,
	FocalLength,
	FNumber,
	SensorWidthMM,
	FarPlaneMaxBlur,
	NearPlaneMaxBlur,
	UseAdaptiveGather,
	GatherQuality,
	BokehMode,
	BokehBladeCount,
	BokehBladeRoundness,
	BlurQuality,
	NearFarDistanceCompensation,
	HighlightBoost,
	BokehBusyFactor,
	PostBlurSmoothing,
	PetzvalStrength,
	HighlightShape,
	HighlightShapeRotationAngle,
	MaxNearCoCRadius,
	MaxFarCoCRadius,
	targetFocus,
	targetFocusFocalLength,
	consoleSelection)

DoF::DoF()
{
	CS_BIND_SETTINGS("PostProcessing.DoF", settings, UseAdaptiveGather, GatherQuality, BokehMode, HighlightShape, targetFocus, consoleSelection);
}

void DoF::DrawSettings()
{
	const auto* cam = owner ? owner->GetActivePhysicalCameraState() : nullptr;
	const bool camActive = cam != nullptr;
	bool adaptiveGather = settings.UseAdaptiveGather;
	if (camActive)
		adaptiveGather = true;

	float autoFocusCoord[2] = { settings.FocusCoord.x, settings.FocusCoord.y };
	float manualFocus = settings.ManualFocusPlane;
	float focalLength = settings.FocalLength;
	float fNumber = settings.FNumber;
	float sensorWidth = settings.SensorWidthMM;
	float transitionSpeed = settings.TransitionSpeed;
	int bladeCount = settings.BokehBladeCount;
	float bladeRoundness = settings.BokehBladeRoundness;
	float shapeRotation = settings.HighlightShapeRotationAngle;
	if (camActive) {
		autoFocusCoord[0] = cam->ScreenPointUV.x;
		autoFocusCoord[1] = cam->ScreenPointUV.y;
		manualFocus = cam->ManualDistanceM;
		focalLength = cam->FocalLengthMM;
		fNumber = cam->FNumber;
		sensorWidth = cam->EffectiveSensorWidthMM;
		transitionSpeed = cam->TransitionSpeed;
		bladeCount = cam->ApertureBladeCount;
		bladeRoundness = cam->ApertureRoundness;
		shapeRotation = std::fmod(cam->ApertureBladeRotationDeg, 360.0f) / 360.0f;
		DrawCameraControlledNote();
	}

	ImGui::SeparatorText(T("feature.post_processing.do_f.section_focus", "Focus"));
	ImGui::BeginDisabled(camActive);
	ImGui::Checkbox(T("feature.post_processing.do_f.auto_focus", "Auto Focus"), &settings.AutoFocus);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.do_f.auto_focus_desc", "Focus on whatever is under the focus point. When off, Manual Focus sets the distance."));

	if (settings.AutoFocus) {
		const SceneWidgetInterceptor::ProxyScope proxy(&settings.FocusCoord, 1.0f);
		ImGui::SliderFloat2(T("feature.post_processing.do_f.focus_point", "Focus Point"), autoFocusCoord, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T("feature.post_processing.do_f.focus_point_desc", "Screen position auto focus measures, from the top-left (0, 0) to the bottom-right (1, 1)."));
	}
	{
		const SceneWidgetInterceptor::ProxyScope proxy(&settings.ManualFocusPlane, 1.0f);
		ImGui::SliderFloat(T("feature.post_processing.do_f.manual_focus", "Manual Focus"), &manualFocus, 0.1f, 150.0f, "%.2f m");
	}
	{
		const SceneWidgetInterceptor::ProxyScope proxy(&settings.TransitionSpeed, 1.0f);
		ImGui::SliderFloat(T("feature.post_processing.do_f.transition_speed", "Transition Speed"), &transitionSpeed, 0.1f, 1.0f, "%.2f");
	}
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.do_f.transition_speed_desc", "How quickly focus follows a new distance. 1 snaps immediately."));
	Util::Checkbox(T("feature.post_processing.do_f.target_focus", "Target Focus"), settings.targetFocus);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.do_f.target_focus_desc", "Focus on the dialogue speaker or True Directional Movement lock-on target, using its own focal length."));
	if (settings.targetFocus) {
		ImGui::SliderFloat(T("feature.post_processing.do_f.target_focus_focal_length", "Target Focus Focal Length"), &settings.targetFocusFocalLength, 1.0f, 300.0f, "%.1f mm");
	}
	ImGui::EndDisabled();
	Util::Checkbox(T("feature.post_processing.do_f.console_selection", "Console Selection"), settings.consoleSelection);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.do_f.console_selection_desc", "With Target Focus, also focus on the reference selected in the console."));
	if (settings.consoleSelection && currentRef != 0) {
		char selected[64];
		std::snprintf(selected, sizeof(selected), T("feature.post_processing.do_f.selected_reference", "Selected Reference: %08X"), currentRef);
		Util::SettingHint(selected);
	}

	ImGui::SeparatorText(T("feature.post_processing.do_f.section_lens", "Lens"));
	ImGui::BeginDisabled(camActive);
	{
		const SceneWidgetInterceptor::ProxyScope proxy(&settings.FocalLength, 1.0f);
		ImGui::SliderFloat(T("feature.post_processing.do_f.focal_length", "Focal Length"), &focalLength, 1.0f, 300.0f, "%.1f mm");
	}
	{
		const SceneWidgetInterceptor::ProxyScope proxy(&settings.FNumber, 1.0f);
		ImGui::SliderFloat(T("feature.post_processing.do_f.f_number", "F-Number"), &fNumber, 1.0f, 22.0f, "f/%.1f");
	}
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.do_f.f_number_desc", "Lower values open the aperture for a shallower depth of field."));
	{
		const SceneWidgetInterceptor::ProxyScope proxy(&settings.SensorWidthMM, 1.0f);
		ImGui::SliderFloat(T("feature.post_processing.do_f.sensor_width", "Sensor Width"), &sensorWidth, 1.0f, 100.0f, "%.1f mm", ImGuiSliderFlags_AlwaysClamp);
	}
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.do_f.sensor_width_desc", "Horizontal sensor extent the focal length and F-number are expressed for. 36 mm matches a full frame camera."));
	ImGui::EndDisabled();
	if (!camActive && !SceneWidgetInterceptor::IsArmed()) {
		settings.FocusCoord.x = autoFocusCoord[0];
		settings.FocusCoord.y = autoFocusCoord[1];
		settings.ManualFocusPlane = manualFocus;
		settings.TransitionSpeed = transitionSpeed;
		settings.FocalLength = focalLength;
		settings.FNumber = fNumber;
		settings.SensorWidthMM = sensorWidth;
	}

	ImGui::SeparatorText(T("feature.post_processing.do_f.section_blur", "Blur"));
	ImGui::SliderFloat(T("feature.post_processing.do_f.far_plane_max_blur", "Far Plane Max Blur"), &settings.FarPlaneMaxBlur, 0.0f, 8.0f, "%.2f");
	ImGui::SliderFloat(T("feature.post_processing.do_f.near_plane_max_blur", "Near Plane Max Blur"), &settings.NearPlaneMaxBlur, 0.0f, 4.0f, "%.2f");
	ImGui::SliderFloat(T("feature.post_processing.do_f.max_far_coc_radius", "Max Far Blur Radius"), &settings.MaxFarCoCRadius, 0.001f, 0.1f, "%.3f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.do_f.max_far_coc_radius_desc", "Upper bound of the far field blur disc radius, as a fraction of the screen width. Caps how expensive/undersampled the gather can get."));
	ImGui::SliderFloat(T("feature.post_processing.do_f.max_near_coc_radius", "Max Near Blur Radius"), &settings.MaxNearCoCRadius, 0.001f, 0.1f, "%.3f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.do_f.max_near_coc_radius_desc", "Upper bound of the near field blur disc radius, as a fraction of the screen width."));
	ImGui::SliderFloat(T("feature.post_processing.do_f.near_far_plane_distance_compenation", "Near-Far Plane Distance Compenation"), &settings.NearFarDistanceCompensation, 1.0f, 5.0f, "%.2f");
	ImGui::SliderFloat(T("feature.post_processing.do_f.post_blur_smoothing", "Post Blur Smoothing"), &settings.PostBlurSmoothing, 0.0f, 2.0f, "%.2f");

	ImGui::SeparatorText(T("feature.post_processing.do_f.section_bokeh", "Bokeh"));
	const char* bokehModes[] = {
		T("feature.post_processing.do_f.bokeh_mode_procedural", "Procedural"),
		T("feature.post_processing.do_f.bokeh_mode_custom_texture", "Custom Texture (Higher Cost)")
	};
	int bokehMode = settings.BokehMode;
	if (camActive)
		bokehMode = 0;
	ImGui::BeginDisabled(camActive);
	{
		const SceneWidgetInterceptor::ProxyScope proxy(&settings.BokehMode, 1.0f);
		if (ImGui::Combo(T("feature.post_processing.do_f.bokeh_mode", "Bokeh Mode"), &bokehMode, bokehModes, IM_ARRAYSIZE(bokehModes)) && !SceneWidgetInterceptor::IsArmed())
			settings.BokehMode = bokehMode;
	}
	ImGui::EndDisabled();
	if (bokehMode == 0) {
		ImGui::BeginDisabled(camActive);
		{
			const SceneWidgetInterceptor::ProxyScope proxy(&settings.BokehBladeCount, 1.0f);
			ImGui::SliderInt(T("feature.post_processing.do_f.bokeh_blade_count", "Aperture Blades"), &bladeCount, 4, 16, "%d", ImGuiSliderFlags_AlwaysClamp);
		}
		{
			const SceneWidgetInterceptor::ProxyScope proxy(&settings.BokehBladeRoundness, 1.0f);
			ImGui::SliderFloat(T("feature.post_processing.do_f.bokeh_blade_roundness", "Blade Roundness"), &bladeRoundness, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		}
		ImGui::EndDisabled();
		if (!camActive && !SceneWidgetInterceptor::IsArmed()) {
			settings.BokehBladeCount = bladeCount;
			settings.BokehBladeRoundness = bladeRoundness;
		}
		if (!adaptiveGather)
			Util::SettingHint(T("feature.post_processing.do_f.procedural_requires_adaptive", "Procedural blades require Adaptive Gather; the compatibility path uses a circle."), false);
	} else if (owner) {
		const int shapeCount = owner->bokehResources.GetTotalShapeCount();
		const int shape = std::clamp(settings.HighlightShape.Get(), 1, std::max(shapeCount, 1));
		if (!SceneWidgetInterceptor::IsArmed())
			settings.HighlightShape = shape;
		const int selectedShape = shape - 1;
		ImGui::BeginDisabled(SceneWidgetInterceptor::IsArmed());
		if (ImGui::BeginCombo(T("feature.post_processing.do_f.highlight_custom_shape", "Custom Aperture Texture"), owner->bokehResources.GetShapeName(selectedShape))) {
			for (int i = 0; i < shapeCount; ++i) {
				const bool selected = i == selectedShape;
				if (Util::Selectable(owner->bokehResources.GetShapeName(i), selected))
					settings.HighlightShape = i + 1;
				if (selected)
					ImGui::SetItemDefaultFocus();
			}
			ImGui::EndCombo();
		}
		ImGui::EndDisabled();
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T("feature.post_processing.do_f.custom_shape_cost", "Custom textures preserve arbitrary silhouettes but add a texture lookup per gather tap."));
	}
	ImGui::BeginDisabled(camActive);
	{
		const SceneWidgetInterceptor::ProxyScope proxy(&settings.HighlightShapeRotationAngle, 1.0f);
		ImGui::SliderFloat(T("feature.post_processing.do_f.highlight_shape_rotation", "Highlight Shape Rotation"), &shapeRotation, 0.0f, 1.0f, "%.2f");
	}
	ImGui::EndDisabled();
	if (!camActive && !SceneWidgetInterceptor::IsArmed())
		settings.HighlightShapeRotationAngle = shapeRotation;
	ImGui::SliderFloat(T("feature.post_processing.do_f.highlight_boost", "Highlight Boost"), &settings.HighlightBoost, 0.0f, 1.0f, "%.2f");
	ImGui::SliderFloat(T("feature.post_processing.do_f.bokeh_busy_factor", "Bokeh Busy Factor"), &settings.BokehBusyFactor, 0.0f, 1.0f, "%.2f");
	ImGui::SliderFloat(T("feature.post_processing.do_f.petzval_strength", "Petzval Strength"), &settings.PetzvalStrength, 0.0f, 2.0f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.do_f.petzval_strength_desc", "Stretches out-of-focus highlights toward the frame edges, like the swirly bokeh of vintage lenses."));

	ImGui::SeparatorText(T("feature.post_processing.do_f.section_quality", "Quality"));
	ImGui::BeginDisabled(camActive);
	{
		const SceneWidgetInterceptor::ProxyScope proxy(&settings.UseAdaptiveGather, 1.0f);
		if (ImGui::Checkbox(T("feature.post_processing.do_f.adaptive_gather", "Adaptive Gather"), &adaptiveGather) && !SceneWidgetInterceptor::IsArmed())
			settings.UseAdaptiveGather = adaptiveGather;
	}
	ImGui::EndDisabled();
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.do_f.adaptive_gather_desc", "Uses a fixed low-sample kernel and a CoC-aware image pyramid."));
	if (adaptiveGather) {
		const char* gatherQuality[] = {
			T("feature.post_processing.do_f.gather_quality_performance", "Performance (4 rings)"),
			T("feature.post_processing.do_f.gather_quality_quality", "Quality (5 rings)")
		};
		Util::Combo(T("feature.post_processing.do_f.gather_quality", "Gather Quality"), settings.GatherQuality, gatherQuality, IM_ARRAYSIZE(gatherQuality));
	}
	if (!adaptiveGather)
		ImGui::SliderFloat(T("feature.post_processing.do_f.blur_quality", "Compatibility Blur Quality"), &settings.BlurQuality, 2.0f, 30.0f, "%.1f");
}

void DoF::DrawDebugSection()
{
	Util::SectionCard card("##DoFFocus", ICON_TI_APERTURE, T("feature.post_processing.do_f.debug_card_focus", "Focus"));
	Util::DrawDebugValueRows("##DoFFocusRows", {
												   { T("feature.post_processing.do_f.debug_distance", "Distance"), Util::DebugNum(debugDistance) },
												   { T("feature.post_processing.do_f.debug_focus_plane", "Focus Plane"), Util::DebugNum(debugFocusPlane) },
											   });
}

void DoF::RestoreDefaultSettings()
{
	settings = {};
}

void DoF::LoadSettings(json& o_json)
{
	settings = o_json;
}

void DoF::SaveSettings(json& o_json)
{
	o_json = settings;
}

void DoF::UpdateProceduralBokehSamples(int bladeCount, float bladeRoundness)
{
	bladeCount = std::clamp(bladeCount, 4, 16);
	const float roundness = std::clamp(bladeRoundness, 0.0f, 1.0f);
	if (bladeCount == cachedBokehBladeCount && roundness == cachedBokehBladeRoundness)
		return;

	constexpr float pi = std::numbers::pi_v<float>;
	constexpr float tau = 2.0f * pi;
	const float sector = tau / float(bladeCount);
	const float circumRadius = std::sqrt((2.0f * pi) / (float(bladeCount) * std::sin(sector)));
	const float incircleRadius = circumRadius * std::cos(pi / float(bladeCount));
	auto boundaryRadius = [&](float angle) {
		const float edgeNormal = (std::floor(angle / sector) + 0.5f) * sector;
		const float alpha = std::remainder(angle - edgeNormal, sector);
		const float polygonRadius = incircleRadius / std::max(std::cos(alpha), 1e-4f);
		return std::lerp(polygonRadius, 1.0f, roundness);
	};

	// Linear interpolation between a regular polygon and a circle needs a small area correction at
	// intermediate roundness. Integrating the radial function keeps blur energy independent of UI.
	constexpr int integrationSteps = 2048;
	float twiceArea = 0.0f;
	for (int i = 0; i < integrationSteps; ++i) {
		const float angle = (float(i) + 0.5f) * tau / float(integrationSteps);
		const float radius = boundaryRadius(angle);
		twiceArea += radius * radius * tau / float(integrationSteps);
	}
	const float areaScale = std::sqrt((2.0f * pi) / std::max(twiceArea, 1e-4f));
	proceduralBokehAreaScale = areaScale;

	std::array<BokehResources::ShapeSample, BokehResources::GATHER_SAMPLE_COUNT> samples{};
	int sampleIndex = 0;
	float maxRadius = 1.0f;
	for (int ring = 1; ring <= 5; ++ring) {
		const int samplesOnRing = ring * 8;
		// Leave half a sample footprint outside the last ring. This places the ring centers at
		// r/(ringCount+0.5), so bilinear footprints cover the aperture edge instead of piling their
		// centers directly onto it.
		const float ringRadius = float(ring) / 5.5f;
		const float angleOffset = (ring & 1) ? pi / float(samplesOnRing) : 0.0f;
		for (int i = 0; i < samplesOnRing; ++i) {
			const float angle = angleOffset + float(i) * tau / float(samplesOnRing);
			const float radius = ringRadius * boundaryRadius(angle) * areaScale;
			const float fourRingScale = ring <= 4 ? (5.5f / 4.5f) : 1.0f;
			maxRadius = std::max(maxRadius, radius * fourRingScale);
			samples[sampleIndex++] = {
				std::cos(angle) * radius,
				std::sin(angle) * radius,
				float(ring - 1) / 5.0f,
				ringRadius
			};
		}
	}

	proceduralSamples = samples;
	const float analyticMaxRadius = std::lerp(circumRadius, 1.0f, roundness) * areaScale;
	proceduralBokehMaxRadius = std::max(maxRadius, analyticMaxRadius);
	cachedBokehBladeCount = bladeCount;
	cachedBokehBladeRoundness = roundness;
}

// Focus target resolution (camera position, reference projection, dialogue and
// TDM lookup) lives in CinematicCamera::FocusResolver, shared with the
// Cinematic Camera focus modes. See CinematicCamera.cpp.

DoF::Frame DoF::PrepareFrame(float a_width, float a_height)
{
	Frame frame;
	Settings renderSettings = settings;
	float focusLen = renderSettings.FocalLength;
	float fNumber = renderSettings.FNumber;
	float sensorWidthMM = renderSettings.SensorWidthMM;
	float transitionSpeed = renderSettings.TransitionSpeed;
	float nearBlur = renderSettings.NearPlaneMaxBlur;
	CinematicCamera::FocusResolver::Focus focus{ renderSettings.AutoFocus, renderSettings.FocusCoord, renderSettings.ManualFocusPlane };
	int bladeCount = renderSettings.BokehBladeCount;
	float bladeRoundness = renderSettings.BokehBladeRoundness;
	bool noTarget = false;

	// The focus points come from the adopted snapshot.
	const auto* block = owner ? Snapshot::CurrentBlock<PostProcessing::Block>() : nullptr;
	const auto* cam = block && block->cameraValid ? &block->camera : nullptr;
	if (block && block->consoleRefSet)
		currentRef = block->consoleRef;
	if (cam) {
		focusLen = cam->FocalLengthMM;
		fNumber = cam->FNumber;
		sensorWidthMM = cam->EffectiveSensorWidthMM;
		transitionSpeed = cam->TransitionSpeed;
		bladeCount = cam->ApertureBladeCount;
		bladeRoundness = cam->ApertureRoundness;
		// The Target mode never swaps the focal length: the unified lens always wins.
		focus = CinematicCamera::FocusResolver::Resolve(*cam, block->cameraTarget, block->player);
	} else if (block) {
		if (renderSettings.targetFocus) {
			// Without a target the frame keeps its constants (a 1 mm lens, no near blur), and run says the image stays as it is.
			focusLen = 1.0f;
			nearBlur = 0.0f;
			focus.automatic = false;
			const auto target = CinematicCamera::FocusResolver::See(block->dofTarget);
			noTarget = !target;
			if (target) {
				debugDistance = target->distance;
				nearBlur = renderSettings.NearPlaneMaxBlur;
				focusLen = renderSettings.targetFocusFocalLength;
				focus.On(*target);
			}
		}
		// RaceMenu always autofocuses the player, regardless of the configured mode.
		if (const auto player = CinematicCamera::FocusResolver::See(block->player)) {
			focusLen = RaceMenuFocalLengthMM;
			focus.On(*player);
		}
	}
	const float manualFocus = focus.manualM * 0.001f;  // in KM
	debugFocusPlane = manualFocus;

	frame.postSmoothing = renderSettings.PostBlurSmoothing >= 0.01f;
	frame.cameraLens = cam != nullptr;

	const uint halfResX = std::max(1u, (uint)a_width / 2);
	const uint halfResY = std::max(1u, (uint)a_height / 2);
	const uint tileDimX = std::max(1u, (halfResX + 7) / 8);
	const uint tileDimY = std::max(1u, (halfResY + 7) / 8);
	UpdateProceduralBokehSamples(bladeCount, bladeRoundness);

	const int requestedBokehMode = cam ? 0 : std::clamp(renderSettings.BokehMode.Get(), 0, 1);
	int customShapeIndex = 0;
	bool customShapeLoaded = false;
	if (owner && requestedBokehMode == 1) {
		customShapeIndex = std::clamp(renderSettings.HighlightShape - 1, 0, std::max(owner->bokehResources.GetTotalShapeCount() - 1, 0));
		customShapeLoaded = owner->bokehResources.GetShape(customShapeIndex) != nullptr;
	}
	const uint bokehMode = requestedBokehMode == 1 && customShapeLoaded ? 1u : 0u;
	frame.customShapeIndex = customShapeIndex;
	const float customShapeRadiusScale = bokehMode == 1 ? owner->bokehResources.GetShapeSampleRadiusScale(customShapeIndex) : 1.0f;
	const float bokehMaxRadius = bokehMode == 1 ? owner->bokehResources.GetShapeSampleMaxRadius(customShapeIndex) : proceduralBokehMaxRadius;

	// Tile propagation carries the near disc reach itself, so the same low-resolution dilation used
	// for group culling now replaces the two old half-resolution Gaussian passes.
	const float wantNearRadiusPx = std::max(renderSettings.MaxNearCoCRadius, 1e-4f) * a_width * std::max(nearBlur, 0.0f) * bokehMaxRadius;
	constexpr float conservativeTileStepPx = 16.0f * 0.70710678f;
	const uint tileDilateRadius = wantNearRadiusPx > 0.0f ? std::min(48u, (uint)std::ceil(wantNearRadiusPx / conservativeTileStepPx) + 1u) : 0u;
	const float nearMaxReachPx = tileDilateRadius > 0u ? std::min(wantNearRadiusPx, (float)(tileDilateRadius - 1u) * conservativeTileStepPx) : 0.0f;

	frame.constants = {
		.TransitionSpeed = transitionSpeed,
		.FocusCoord = focus.uv,
		.ManualFocusPlane = manualFocus,
		.FocalLength = focusLen,
		.FNumber = fNumber,
		.FarPlaneMaxBlur = renderSettings.FarPlaneMaxBlur,
		.NearPlaneMaxBlur = nearBlur,
		.BlurQuality = std::clamp(renderSettings.BlurQuality, 2.0f, 30.0f),
		.NearFarDistanceCompensation = renderSettings.NearFarDistanceCompensation,
		.BokehBusyFactor = renderSettings.BokehBusyFactor,
		.HighlightBoost = renderSettings.HighlightBoost,
		.PostBlurSmoothing = renderSettings.PostBlurSmoothing,
		.HighlightShape = bokehMode == 1 ? (uint)renderSettings.HighlightShape : 0u,
		.HighlightShapeRotationAngle = cam ? std::fmod(cam->ApertureBladeRotationDeg, 360.0f) / 360.0f : renderSettings.HighlightShapeRotationAngle,
		.PetzvalStrength = renderSettings.PetzvalStrength,
		.AutoFocus = focus.automatic,
		.MaxNearCoCRadius = std::max(renderSettings.MaxNearCoCRadius, 1e-4f),
		.MaxFarCoCRadius = std::max(renderSettings.MaxFarCoCRadius, 1e-4f),
		.TileDilateRadius = tileDilateRadius,
		.CoCTileDimX = tileDimX,
		.CoCTileDimY = tileDimY,
		.HalfResDimX = halfResX,
		.HalfResDimY = halfResY,
		.BokehMode = bokehMode,
		.CustomShapeRadiusScale = customShapeRadiusScale,
		.BokehMaxRadius = bokehMaxRadius,
		.NearMaxReachPx = nearMaxReachPx,
		.BokehBladeCount = (uint)std::clamp(bladeCount, 4, 16),
		.BokehBladeRoundness = std::clamp(bladeRoundness, 0.0f, 1.0f),
		.ProceduralBokehAreaScale = proceduralBokehAreaScale,
		.SensorWidthMM = std::max(sensorWidthMM, 1.0f)
	};
	frame.run = !noTarget;
	return frame;
}

const std::array<BokehResources::ShapeSample, BokehResources::GATHER_SAMPLE_COUNT>& DoF::BokehSamples(const Frame& a_frame) const
{
	if (a_frame.constants.BokehMode == 1 && owner) {
		if (const auto* samples = owner->bokehResources.GetShapeSamples(a_frame.customShapeIndex))
			return *samples;
	}
	return proceduralSamples;
}
