// The Physical Sky Clouds and Weather Effects tabs: cloud status, layer profile, the cloud layer
// sections, quality presets, vanilla clouds and lightning.
// It is kept apart from PhysicalSky.cpp, which holds the rendering, so each file stays readable.
// The other tabs and the Debug section are in PhysicalSkyUI.cpp.

#include "Features/PhysicalSky.h"
#include "Features/PhysicalSky/PhysicalSkyInternal.h"
#include "Snapshot/FrameCamera.h"

#include <algorithm>
#include <cfloat>
#include <cmath>

#include "CSEditor/EditorWindow.h"
#include "CSEditor/SceneManager/SceneWidgetInterceptor.h"
#include "Features/PhysicalSky/ORGVolumetricClouds.h"
#include "I18n/I18n.h"
#include "State.h"

#define I18N_KEY_PREFIX "feature.physical_sky."
#include "Util.h"

using PhysicalSkyDetail::GetCurrentWorldspaceEditorID;

void PhysicalSky::SettingsClouds()
{
	DrawCloudStatus();
	ImGui::Spacing();

	ImGui::BeginDisabled(!settings.enableVolumetricClouds);
	SettingsVolumetricClouds();
	ImGui::EndDisabled();

	ImGui::Spacing();
	DrawVanillaCloudSection();
}

void PhysicalSky::DrawCloudStatus()
{
	const bool scene = SceneWidgetInterceptor::IsArmed();
	static Util::ConfirmationPopup redesignWarning;

	// Stays off until the warning is accepted; scene replicas bind the checkbox, so they skip it
	if (Util::Checkbox(T(TKEY("enable_volumetric_clouds"), "Enable Volumetric Clouds"), settings.enableVolumetricClouds) && settings.enableVolumetricClouds && !scene) {
		settings.enableVolumetricClouds = false;
		redesignWarning.title = std::format("{}###VolumetricCloudsRedesignWarning", T(TKEY("volumetric_clouds_warning_title"), "Experimental Volumetric Clouds"));
		redesignWarning.message = T(TKEY("volumetric_clouds_warning"),
			"Volumetric clouds are experimental and will be redesigned in upcoming updates. Their settings may be reset or lost after an update.");
		redesignWarning.confirmLabel = T(TKEY("volumetric_clouds_warning_confirm"), "Enable Anyway");
		redesignWarning.Request();
	}
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("enable_volumetric_clouds_tooltip"), "Enable ray-marched volumetric clouds with NDF-based cloud shapes."));
	ImGui::SameLine();
	Util::Badge(T("feature.post_processing.experimental_badge", "Experimental"), Util::Colors::GetWarning());
	if (redesignWarning.Draw())
		settings.enableVolumetricClouds = true;

	if (settings.enableVolumetricClouds) {
		const bool ready = VolumetricCloudsEnabled() && ShadersOK();
		ImGui::SameLine();
		Util::Badge(ready ? T(TKEY("cloud_status_ready"), "Ready") : T(TKEY("cloud_status_unavailable"), "Not Ready"),
			ready ? Util::Colors::GetSuccess() : Util::Colors::GetWarning());
		if (ImGui::IsItemHovered())
			Util::AddTooltip(T(TKEY("cloud_status_tooltip"),
				"Ready means the cloud shaders and the generated shape noise are available. Not Ready usually means shaders are still compiling or a required cloud texture is missing."));
		if (volumetricScreenResourcesFailed)
			Util::Text::WrappedWarning("%s", T(TKEY("cloud_targets_failed"),
												 "Volumetric clouds are off for this session because their screen targets could not be created, usually from running out of video memory. Restart the game to retry."));
	}

	if (scene) {
		if (!settings.enableVolumetricClouds)
			Util::Text::WrappedWarning("%s", T(TKEY("cloud_scene_disabled_global"),
												 "Volumetric clouds are disabled in the global feature settings, so this scene cannot show clouds until they are enabled there."));
		else
			Util::Text::WrappedSecondary("%s", T(TKEY("cloud_scene_scope"),
												   "Editing this scene's cloud weather. Map source, noise inputs and rendering quality stay global and are hidden here."));
	}

	DrawCloudLayerProfile();
}

void PhysicalSky::DrawCloudLayerProfile()
{
	const auto& low = settings.cloudLayer.low;
	const auto& cirrus = settings.cloudLayer.cirrus;
	const float2 altitudeKm = low.GetNdfAltitudeRangeKm();
	const float cirrusKm = cirrus.GetAltitudeKm();
	const auto middleAltitude = settings.cloudLayer.middle.GetAltitudeRange();
	const float scale = Util::GetUIScale();
	const float width = ImGui::GetContentRegionAvail().x;
	const float height = 184.0f * scale;
	if (width < 240.0f * scale || height <= 0.0f)
		return;

	const ImVec2 min = ImGui::GetCursorScreenPos();
	const ImVec2 max{ min.x + width, min.y + height };
	auto* drawList = ImGui::GetWindowDrawList();
	const ImVec4 accent = Util::Colors::GetAccent();
	const ImVec4 secondary = Util::Colors::GetSecondary();
	const ImU32 textColor = ImGui::GetColorU32(ImGuiCol_Text);
	const ImU32 mutedColor = ImGui::ColorConvertFloat4ToU32(secondary);
	const ImVec4 frame = ImGui::GetStyleColorVec4(ImGuiCol_FrameBg);
	const ImU32 panelColor = ImGui::ColorConvertFloat4ToU32({ frame.x, frame.y, frame.z, 0.35f });
	const ImU32 bandEdge = ImGui::ColorConvertFloat4ToU32({ accent.x, accent.y, accent.z, 0.85f });
	const ImU32 gridColor = ImGui::ColorConvertFloat4ToU32({ accent.x, accent.y, accent.z, 0.12f });
	const ImVec4 popup = ImGui::GetStyleColorVec4(ImGuiCol_PopupBg);
	const ImU32 chipColor = ImGui::ColorConvertFloat4ToU32({ popup.x, popup.y, popup.z, 0.82f });
	const float rounding = ImGui::GetStyle().FrameRounding;

	drawList->AddRectFilled(min, max, panelColor, rounding);

	const float left = min.x + 14.0f * scale;
	const float right = max.x - 14.0f * scale;
	const float top = min.y + 14.0f * scale;
	const float bottom = max.y - 14.0f * scale;
	const float maxKm = std::max({ altitudeKm.y, cirrus.enabled ? cirrusKm : 0.0f,
							settings.cloudLayer.middle.enabled ? middleAltitude.y * .001f : 0.f, 4.0f }) *
	                    1.12f;
	const auto yFor = [&](float km) {
		const float t = std::clamp(std::log1p(std::max(km, 0.0f) * 2.0f) / std::log1p(maxKm * 2.0f), 0.0f, 1.0f);
		return bottom - t * (bottom - top);
	};
	const auto labelAt = [&](const char* a_label, float centerY, ImU32 a_color, bool a_chip = false) {
		const ImVec2 size = ImGui::CalcTextSize(a_label);
		const float y = std::clamp(centerY - size.y * 0.5f, top, bottom - size.y);
		const ImVec2 pos{ left + 8.0f * scale, y };
		if (a_chip) {
			const ImVec2 pad{ 6.0f * scale, 2.0f * scale };
			drawList->AddRectFilled({ pos.x - pad.x, pos.y - pad.y },
				{ pos.x + size.x + pad.x, pos.y + size.y + pad.y }, chipColor, 3.0f * scale);
		}
		drawList->AddText(pos, a_color, a_label);
	};

	const float baseY = yFor(altitudeKm.x);
	const float topY = yFor(altitudeKm.y);
	const auto* slab = settings.enableVolumetricClouds && texCloudCrossSection && cloudCrossSectionReady ?
	                       texCloudCrossSection->srv.get() :
	                       nullptr;
	const int bandStrips = 12;
	for (int i = 0; i < bandStrips; ++i) {
		const float t0 = static_cast<float>(i) / bandStrips;
		const float t1 = static_cast<float>(i + 1) / bandStrips;
		const float alpha = slab ? std::lerp(0.22f, 0.08f, (t0 + t1) * 0.5f) :
		                           std::lerp(0.36f, 0.15f, (t0 + t1) * 0.5f);
		const ImU32 color = ImGui::ColorConvertFloat4ToU32({ accent.x, accent.y, accent.z, alpha });
		drawList->AddRectFilled({ left, topY + (baseY - topY) * t0 }, { right, topY + (baseY - topY) * t1 + 1.0f }, color);
	}
	if (slab) {
		drawList->AddImage(reinterpret_cast<ImTextureID>(slab), { left, topY }, { right, baseY },
			{ 0, 0 }, { 1, 1 }, IM_COL32(255, 255, 255, 238));
	}
	drawList->AddRect({ left, topY }, { right, baseY }, bandEdge, 4.0f * scale, 0, 1.0f * scale);

	// A quiet axis on the left, with ticks where the data actually sits.
	drawList->AddLine({ left - 7.0f * scale, top }, { left - 7.0f * scale, bottom }, gridColor, 1.0f * scale);
	drawList->AddLine({ left - 10.0f * scale, baseY }, { left, baseY }, gridColor, 1.0f * scale);
	drawList->AddLine({ left - 10.0f * scale, topY }, { left, topY }, gridColor, 1.0f * scale);

	const std::string lowLabel = std::format("{}  {:.0f}-{:.0f} m", T(TKEY("cloud_profile_low"), "Low clouds"),
		altitudeKm.x * 1000.0f, altitudeKm.y * 1000.0f);
	labelAt(lowLabel.c_str(), (topY + baseY) * 0.5f, textColor, slab != nullptr);

	if (settings.cloudLayer.middle.enabled) {
		const float middleBottom = yFor(middleAltitude.x * .001f);
		const float middleTop = yFor(middleAltitude.y * .001f);
		drawList->AddRectFilled({ left, middleTop }, { right, middleBottom }, ImGui::GetColorU32({ accent.x, accent.y, accent.z, .18f }));
		drawList->AddRect({ left, middleTop }, { right, middleBottom }, bandEdge);
		const auto label = std::format("{}  {:.0f}-{:.0f} m", T(TKEY("cloud_profile_middle"), "Middle clouds (As / Ac)"), middleAltitude.x, middleAltitude.y);
		labelAt(label.c_str(), (middleTop + middleBottom) * .5f, textColor);
	}
	if (cirrus.enabled) {
		const float cirrusY = yFor(cirrusKm);
		drawList->AddLine({ left, cirrusY }, { right, cirrusY },
			ImGui::ColorConvertFloat4ToU32({ accent.x, accent.y, accent.z, 0.65f }), 1.5f * scale);
		drawList->AddLine({ left - 10.0f * scale, cirrusY }, { left, cirrusY }, gridColor, 1.0f * scale);
		const std::string cirrusLabel = std::format("{}  {:.0f} m", T(TKEY("cloud_profile_cirrus"), "Cirrus"), cirrusKm * 1000.0f);
		labelAt(cirrusLabel.c_str(), cirrusY - ImGui::GetTextLineHeight() * 0.75f, textColor);
	}

	labelAt(T(TKEY("cloud_profile_ground"), "Ground  0 m"), bottom - ImGui::GetTextLineHeight() * 0.5f, mutedColor);
	ImGui::Dummy({ width, height });
}

void PhysicalSky::SettingsWeatherEffects()
{
	if (!settings.enableVolumetricClouds)
		ImGui::TextWrapped("%s", T(TKEY("lightning_cloud_requirement"), "Lightning requires volumetric clouds. Enable them in Clouds to see the effect."));
	if (ImGui::CollapsingHeader(T(TKEY("lightning_section"), "Lightning"), ImGuiTreeNodeFlags_DefaultOpen)) {
		ImGui::SliderFloat(T(TKEY("lightning_intensity"), "Lightning Intensity"), &settings.lightningIntensity, 0.f, 4.f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		Util::HoverTip(T(TKEY("lightning_intensity_desc"), "Controls lightning, its illumination and thunder using Physical Sky weather settings, independently of vanilla weather. A nonzero value replaces vanilla flashes and thunder; zero restores them."));
		ImGui::DragFloat(T(TKEY("lightning_rate"), "Discharge Rate"), &settings.lightning.rate, 0.1f, 0.f, 600.f, "%.1f / min", ImGuiSliderFlags_AlwaysClamp);
		Util::HoverTip(T(TKEY("lightning_rate_desc"), "Requested average discharge rate from Physical Sky weather settings. Discharges do not overlap, and preparing a new cloud source limits the actual frequency. Zero stops automatic discharges but keeps vanilla lightning suppressed while Lightning Intensity is nonzero."));
		ImGui::DragFloat2(T(TKEY("lightning_distance"), "Discharge Distance Range"), &settings.lightning.distanceRange.x, 0.05f, 0.05f, 50.f, "%.2f km", ImGuiSliderFlags_AlwaysClamp);
		Util::HoverTip(T(TKEY("lightning_distance_desc"), "Minimum and maximum horizontal distance from the camera. A local storm uses its own footprint within this range."));
		ImGui::DragFloat(T(TKEY("lightning_radius"), "Luminous Cloud Radius"), &settings.lightning.radius, 10.f, 10.f, 5000.f, "%.0f m", ImGuiSliderFlags_AlwaysClamp);
		Util::HoverTip(T(TKEY("lightning_radius_desc"), "Equivalent radius of the luminous cloud patch. A larger radius increases both its visible footprint and the area that illuminates the scene."));
		ImGui::DragFloat(T(TKEY("lightning_cloud_luminance"), "Peak Cloud Luminance"), &settings.lightning.cloudLuminance, 10.f, 0.f, 1.0e9f, "%.0f cd/m^2", ImGuiSliderFlags_AlwaysClamp);
		Util::HoverTip(T(TKEY("lightning_cloud_luminance_tooltip"), "Peak luminance of the glowing cloud patch during a stroke. Together with Luminous Cloud Radius it sets how much the flash lights the scene."));
		ImGui::DragFloat(T(TKEY("lightning_channel_luminance"), "Peak Channel Luminance"), &settings.lightning.channelLuminance, 10000.f, 0.f, 1.0e9f, "%.0f cd/m^2", ImGuiSliderFlags_AlwaysClamp);
		Util::HoverTip(T(TKEY("lightning_channel_luminance_tooltip"), "Peak luminance of the visible lightning bolt. Together with Channel Radius it sets the bolt's brightness and its share of the scene lighting."));
		Util::Text::WrappedSecondary("%s", T(TKEY("lightning_photometry_desc"), "Uses the same photometric scale as Solar Illuminance: 1 lux is 1 linear illuminance unit. Luminance and emitting area determine scene illuminance. Calibrated for Linear Lighting and PBR; exposure and lighting multipliers apply afterward. Lightning Intensity multiplies these peak values."));
		ImGui::DragFloat(T(TKEY("lightning_channel_radius"), "Channel Radius"), &settings.lightning.channelRadius, 0.01f, 0.001f, 5.f, "%.3f m", ImGuiSliderFlags_AlwaysClamp);
		Util::HoverTip(T(TKEY("lightning_channel_radius_desc"), "Physical radius of the main luminous channel. Its projected area also determines its contribution to scene illumination."));
		ImGui::SliderInt(T(TKEY("lightning_stroke_count"), "Return Strokes"), &settings.lightning.strokeCount, 1, 1024, "%d", ImGuiSliderFlags_AlwaysClamp);
		Util::HoverTip(T(TKEY("lightning_stroke_count_desc"), "Repeated flashes along one channel, not new lightning locations. A long discharge delays the next location even at a high discharge rate. Use New Lightning to interrupt the current discharge."));
		ImGui::DragFloat(T(TKEY("lightning_stroke_duration"), "Stroke Duration"), &settings.lightning.strokeDuration, 1.f, 1.f, 60000.f, "%.0f ms", ImGuiSliderFlags_AlwaysClamp);
		Util::HoverTip(T(TKEY("lightning_stroke_duration_desc"), "Full optical pulse duration: a fast rise followed by a fading tail. Peak luminance stays fixed; the light received by each frame is integrated over its duration."));
		ImGui::DragFloat(T(TKEY("lightning_stroke_interval"), "Stroke Interval"), &settings.lightning.strokeInterval, 1.f, 1.f, 60000.f, "%.0f ms", ImGuiSliderFlags_AlwaysClamp);
		Util::HoverTip(T(TKEY("lightning_stroke_interval_desc"), "Time between stroke starts, at least one stroke duration. Settings apply to the next discharge or replay."));
		ImGui::SliderFloat(T(TKEY("lightning_stroke_decay"), "Return Stroke Strength"), &settings.lightning.strokeDecay, 0.f, 1.f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		Util::HoverTip(T(TKEY("lightning_stroke_decay_desc"), "Brightness retained by each successive stroke. One keeps every stroke at the configured peak."));
		ImGui::SliderFloat(T(TKEY("lightning_ground_chance"), "Ground Strike Chance"), &settings.lightning.groundChance, 0.f, 100.f, "%.0f %%", ImGuiSliderFlags_AlwaysClamp);
		Util::HoverTip(T(TKEY("lightning_ground_chance_desc"), "Attempts a ground strike against loaded terrain. If no surface is found, the discharge stays near the cloud base."));
		ImGui::SliderFloat(T(TKEY("lightning_base_chance"), "Cloud Base Discharge Chance"), &settings.lightning.cloudBaseChance, 0.f, 100.f, "%.0f %%", ImGuiSliderFlags_AlwaysClamp);
		Util::HoverTip(T(TKEY("lightning_base_chance_desc"), "Chance of a discharge from the cloud base. Together with Ground Strike Chance it cannot exceed 100%; the remainder is lightning embedded in the cloud."));
		ImGui::ColorEdit3(T(TKEY("lightning_color"), "Lightning Color"), &settings.lightning.color.x, ImGuiColorEditFlags_Float);
		Util::HoverTip(T(TKEY("lightning_color_tooltip"), "Tint of the bolt, the cloud glow and the light they cast."));
		settings.SanitizeLightning();
		ImGui::Text(T(TKEY("lightning_duration"), "Discharge Duration: %.2f s"), ((settings.lightning.strokeCount - 1) * settings.lightning.strokeInterval + settings.lightning.strokeDuration) * 0.001f);
		if (settings.enableVolumetricClouds && settings.lightningIntensity > 0.f && !ORGVolumetricClouds::On() &&
			(!csLightningQuery || !csLightningComposite || !csLightningCubeComposite))
			Util::Text::Error("%s", T(TKEY("lightning_unavailable"), "Lightning rendering is unavailable. Nonzero Lightning Intensity still suppresses vanilla flashes and thunder. See the log for details."));
		if (ImGui::Button(T(TKEY("lightning_trigger"), "New Lightning")))
			lightning.Trigger();
		Util::HoverTip(T(TKEY("lightning_trigger_desc"), "Creates a new source using the current distance, radius and event chances. Requires active Physical Sky lightning and a suitable cloud."));
		ImGui::SameLine();
		if (ImGui::Button(T(TKEY("lightning_replay"), "Replay Lightning")))
			lightning.Replay();
		Util::HoverTip(T(TKEY("lightning_replay_desc"), "Replays the last source and channel geometry with the current brightness and timing. Requires active Physical Sky lightning. If there is no previous source, it searches for one within the configured range."));
	}
}

void PhysicalSky::SettingsVolumetricClouds()
{
	DrawLowCloudSection();

	ImGui::SetNextItemOpen(settings.cloudLayer.middle.enabled, ImGuiCond_FirstUseEver);
	if (ImGui::CollapsingHeader(T(TKEY("middle_clouds"), "Middle Clouds (As / Ac)"), ImGuiTreeNodeFlags_SpanAvailWidth))
		MidCloudMapManager::DrawSettings(settings.cloudLayer.middle, ndfTexManager);
	DrawCirrusSection();
	DrawCloudStormSection();
	if (ImGui::CollapsingHeader(T(TKEY("voxel_section"), "Voxel Clouds"), ImGuiTreeNodeFlags_SpanAvailWidth)) {
		const auto camera = Snapshot::FrameCamera::Main().GetCameraPosAdjust();
		voxelCloudManager.DrawSettings(settings.voxelClouds, GetCurrentWorldspaceEditorID(),
			{ camera.x * Util::Units::GAME_UNIT_TO_M, camera.y * Util::Units::GAME_UNIT_TO_M, (camera.z - cbData.zBottom) * Util::Units::GAME_UNIT_TO_M });
	}
	DrawCloudMotionSection();
	DrawCloudLightingSection();
	DrawCloudResourcesSection();
	DrawCloudQualitySection();
}

void PhysicalSky::DrawWeatherMapSection()
{
	const bool scene = SceneWidgetInterceptor::IsArmed();

	if (ImGui::TreeNode(T(TKEY("cloud_weather_map"), "Weather Map"))) {
		Util::Text::WrappedSecondary("%s", T(TKEY("cloud_weather_map_desc"),
											   "Low-cloud coverage, cloud types and height distribution. Noise inputs are configured under Shared Noise & Textures."));
		DrawCloudWeatherPreview(false);
		if (!scene) {
			if (ImGui::TreeNode(T(TKEY("cloud_map_source"), "Map Source"))) {
				ndfManager.DrawNdfSource(settings.cloudMap, ndfTexManager);
				ImGui::TreePop();
			}
			Util::Text::Secondary("%s: %s", T(TKEY("cloud_source_label"), "Source"), NdfManager::GetSettingsTypeName(settings.cloudMap));
		}

		ndfManager.DrawNdfShape(settings.cloudMap.procedural.parameters);

		if (ImGui::TreeNode(T(TKEY("ndf_overlay_section"), "Generator Overlay"))) {
			ndfManager.DrawNdfOverlay(settings.cloudMap, ndfTexManager);
			ImGui::TreePop();
		}

		ImGui::TreePop();
	}
}

void PhysicalSky::DrawCloudWeatherPreview(bool middle, bool standalone)
{
	const size_t layer = middle ? 1 : 0;
	ImGui::PushID(middle ? "MiddleWeatherPreview" : "LowWeatherPreview");
	if (!standalone) {
		const float available = ImGui::GetContentRegionAvail().x;
		ImGui::Checkbox(T(TKEY("cloud_preview_show"), "Show live preview"), &showCloudWeatherPreview[layer]);
		auto* editor = EditorWindow::GetSingleton();
		if (editor->open) {
			const auto* label = T(TKEY("cloud_preview_open_window"), "Open in Editor window");
			const auto& style = ImGui::GetStyle();
			if (ImGui::GetItemRectSize().x + style.ItemSpacing.x + ImGui::CalcTextSize(label).x + style.FramePadding.x * 2.f <= available)
				ImGui::SameLine();
			if (Util::Button(label)) {
				editor->showCloudWeatherMaps = true;
				editor->cloudWeatherPreviewTab = static_cast<int>(layer);
			}
		}
	}
	if (standalone || showCloudWeatherPreview[layer]) {
		const auto& live = globals::features::physicalSky;
		if (!loaded || !live.cbData.enabled || !live.settings.enableVolumetricClouds || (middle && !live.settings.cloudLayer.middle.enabled)) {
			Util::Text::WrappedSecondary("%s", T(TKEY("cloud_preview_inactive"), "Enable this cloud layer in the active scene to generate its live weather map."));
		} else {
			const char* channels[] = {
				T(TKEY("ndf_preview_coverage"), "Coverage"),
				T(TKEY("cloud_preview_type"), "Cloud type"),
				T(TKEY("ndf_preview_bottom_height"), "Bottom height"),
				T(TKEY("ndf_preview_top_height"), "Top height")
			};
			auto& channel = cloudWeatherPreviewChannel[layer];
			ImGui::Combo(T(TKEY("cloud_preview_channel"), "Display"), &channel, channels, IM_ARRAYSIZE(channels));
			Util::Text::WrappedSecondary("%s", T(TKEY("cloud_preview_live_hint"), "Live map of the active scene, including weather transitions. It shows the weather field before cloud detail and density scaling."));
			if (channel == 0)
				Util::Text::WrappedSecondary("%s", T(TKEY("cloud_preview_coverage_legend"), "Black: clear; white: full coverage"));
			else if (channel == 1)
				Util::Text::WrappedSecondary("%s", middle ? T(TKEY("cloud_preview_middle_type_legend"), "Black: altostratus (As); white: altocumulus (Ac)") : T(TKEY("cloud_preview_low_type_legend"), "Black to white: increasing cloud type at the top"));
			else
				Util::Text::WrappedSecondary("%s", T(TKEY("cloud_preview_height_legend"), "Black: layer base; white: top of the layer's height range"));
			const auto maps = ndfManager.GetNdf(live.settings.cloudMap, ndfTexManager);
			const auto* id = standalone ? (middle ? "middleWeatherWindow" : "lowWeatherWindow") : (middle ? "middleWeatherInline" : "lowWeatherInline");
			ID3D11ShaderResourceView* source = middle ? midCloudMapManager.Weather() : channel >= 2 ? maps.height :
			                                                                                          maps.modeling;
			const uint32_t component = middle ? std::array{ 1u, 4u, 2u, 3u }[channel] : std::array{ 1u, 2u, 1u, 2u }[channel];
			const float width = std::max(1.f, std::min(ImGui::GetContentRegionAvail().x, ImGui::GetFontSize() * (standalone ? 32.f : 20.f)));
			texturePreview.DrawMap(source, id, component, middle && channel != 0, width);
		}
	}
	ImGui::PopID();
}

void PhysicalSky::DrawCloudResourcesSection()
{
	if (SceneWidgetInterceptor::IsArmed())
		return;

	if (ImGui::CollapsingHeader(T(TKEY("cloud_resources"), "Shared Noise & Textures"), ImGuiTreeNodeFlags_SpanAvailWidth)) {
		Util::Text::WrappedSecondary("%s", T(TKEY("cloud_resources_desc"),
											   "Global inputs shared by the cloud layers. Weather noise supplies coverage and type; shape noise adds detail to low and middle clouds."));
		if (ImGui::TreeNode(T(TKEY("cloud_weather_noise"), "Weather Noise"))) {
			ndfManager.DrawNdfNoise(settings.cloudMap, ndfTexManager);
			ImGui::TreePop();
		}
		if (ImGui::TreeNode(T(TKEY("cloud_shape_noise"), "Shape Noise"))) {
			cloudNoiseGenerator.DrawSettings(settings.cloudNoise);
			ImGui::Checkbox(T(TKEY("ndf_use_voxel_noise"), "Use NVDF Noise for NDF Clouds"), &settings.cloudNoise.useVoxelNoise);
			ImGui::TreePop();
		}
		if (ImGui::TreeNode(T(TKEY("ndf_texture_inputs"), "Texture inputs"))) {
			ndfTexManager.DrawUI();
			ImGui::TreePop();
		}
		if (Util::Button(T(TKEY("reload_cloud_textures"), "Reload Cloud Textures"), { -FLT_MIN, 0 })) {
			ndfTexManager.Reload();
			localNdfManager.RefreshAssets();
			LoadCloudTextures();
		}
		ImGui::Text("%s: %s", T(TKEY("cloud_shape_source"), "Shape source"),
			(settings.cloudNoise.procedural || !importedShapeNoiseSrv) ? T(TKEY("cloud_source_generated"), "Generated") : T(TKEY("cloud_source_dds"), "DDS"));
		ImGui::Text("%s: %s", T(TKEY("cloud_profile_source"), "Profile source"), T(TKEY("cloud_source_dds"), "DDS"));
		ImGui::Text("%s: %s", T(TKEY("cloud_adjustment_source"), "Adjustment source"), settings.cloudNoise.procedural ? T(TKEY("cloud_source_generated"), "Generated") : T(TKEY("cloud_source_dds"), "DDS"));
		if (baseShapeNoiseSrv && cloudProfileLutSrv && cloudAdjustmentLutSrv)
			ImGui::TextColored(Util::Colors::GetSuccess(), "%s", T(TKEY("cloud_textures_loaded"), "Cloud Textures: Loaded"));
		else if (!cloudProfileLutSrv || !importedAdjustmentLutSrv)
			Util::Text::WrappedWarning("%s", T(TKEY("cloud_luts_missing"), "Cloud Textures: Required Nubis LUTs missing or invalid"));
		else
			Util::Text::WrappedWarning("%s", T(TKEY("cloud_textures_preparing"), "Cloud Textures: Preparing"));
	}
}

void PhysicalSky::DrawLowCloudSection()
{
	auto& low = settings.cloudLayer.low;

	ImGui::SetNextItemOpen(true, ImGuiCond_FirstUseEver);
	if (ImGui::CollapsingHeader(T(TKEY("composition"), "Low Clouds"), ImGuiTreeNodeFlags_SpanAvailWidth)) {
		Util::Text::WrappedSecondary("%s", T(TKEY("cloud_low_desc"),
											   "The main deck: altitude and scale, silhouette shaping, and opacity."));

		ImGui::SeparatorText(T(TKEY("cloud_density_group"), "Density"));
		ImGui::SliderFloat(T(TKEY("cloud_density_scale"), "Extinction Scale"), &low.densityScale, 0.f, 1.f, "%.3f 1/m");
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", T(TKEY("cloud_density_scale_desc"), "Extinction per meter equals this scale times the reconstructed cloud density. It controls view opacity, sunlight attenuation and cloud shadows. At density 0.1 and scale 0.75, a 40 m path transmits about 5% of light."));

		ImGui::SeparatorText(T(TKEY("cloud_altitude_group"), "Altitude & Scale"));
		ImGui::DragFloat(T(TKEY("ndf_altitude_offset"), "NDF Base Altitude"), &low.ndfAltitudeOffset, 1.f, 0.f, 20000.f, "%.0f m", ImGuiSliderFlags_AlwaysClamp);
		Util::HoverTip(T(TKEY("ndf_altitude_offset_tooltip"), "Altitude of weather-map height 0 above the worldspace ground level. Raises or lowers the whole low-cloud deck."));
		ImGui::DragFloat(T(TKEY("ndf_altitude_scale"), "NDF Height Span"), &low.ndfAltitudeScale, 1.f, 1.f, 20000.f, "%.0f m", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", T(TKEY("ndf_altitude_encoding"), "Altitude = base altitude + NDF height * height span. Applies to both generated and imported maps."));
		ImGui::SliderFloat2(T(TKEY("ndf_scale"), "NDF Scale"), &low.ndfScale.x, 1.f, 50.f, "%.2f km");
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", T(TKEY("ndf_scale_desc"), "Horizontal size of the weather map. Larger values stretch cloud masses across more of the sky."));
		if (ImGui::SliderFloat(T(TKEY("cloud_curvature_radius"), "Cloud Curvature Radius"), &low.curvatureRadius, 25.f, 10000.f, "%.2f km", ImGuiSliderFlags_Logarithmic))
			volMainHistoryValid = false;
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", T(TKEY("cloud_curvature_radius_desc"), "Controls how far clouds bend below the horizon. Smaller radii curve them more; NDF thickness is unaffected."));

		DrawWeatherMapSection();

		ImGui::SeparatorText(T(TKEY("cloud_shape_group"), "Shape"));
		Util::Text::WrappedSecondary("%s", T(TKEY("cloud_weather_shape_desc"), "These weather controls shape both global and local NDF clouds. A local map changes coverage, types and heights; it does not carry a separate density or softness preset."));
		ImGui::SliderFloat(T(TKEY("cloud_bottom_spread_scale"), "Bottom Spread"), &low.bottomSpreadScale, 0.f, 1.f, "%.3f");
		Util::HoverTip(T(TKEY("cloud_bottom_spread_scale_tooltip"), "Widens cloud bases by boosting thin coverage near the bottom of each cloud. 0 keeps the bases as narrow as the coverage alone gives."));
		ImGui::SliderFloat(T(TKEY("cloud_bottom_spread_height"), "Bottom Spread Height"), &low.bottomSpreadHeight, 0.001f, 1.f, "%.3f");
		Util::HoverTip(T(TKEY("cloud_bottom_spread_height_tooltip"), "Fraction of the cloud's height over which Bottom Spread fades out. Small values widen only the very base."));
		ImGui::SliderFloat(T(TKEY("cloud_bottom_softness"), "Bottom Softness"), &low.bottomSoftness, 0.f, 1.f, "%.3f");
		Util::HoverTip(T(TKEY("cloud_bottom_softness_tooltip"), "How gradually density builds up from the cloud base. Higher values give hazier bases; lower values give firmer, flatter ones."));
		ImGui::SliderFloat(T(TKEY("cloud_bottom_softness_height"), "Bottom Softness Height"), &low.bottomSoftnessHeight, 0.f, 1.f, "%.3f");
		Util::HoverTip(T(TKEY("cloud_bottom_softness_height_tooltip"), "How far up the cloud the soft base reaches. At 1 the density ramp spans the whole cloud height; small values confine it to the bottom."));
		ImGui::SliderFloat(T(TKEY("cloud_top_expansion"), "Top Expansion"), &low.topExpansionScale, 0.f, 1.f, "%.3f");
		Util::HoverTip(T(TKEY("cloud_top_expansion_tooltip"), "Blends cloud tops toward the expanded profile of the vertical adjustment texture, giving fuller, rounder tops. 0 uses the plain cloud-type profile."));
		if (ImGui::TreeNode(T(TKEY("cloud_local_section"), "Local Cloud"))) {
			Util::Text::WrappedSecondary("%s", T(TKEY("cloud_local_desc"),
												   "A single authored cloud map placed in the world for hero shapes; it replaces the weather map inside its rectangle."));
			const auto camera = Snapshot::FrameCamera::Main().GetCameraPosAdjust();
			localNdfManager.DrawSettings(settings.cloudMap, GetCurrentWorldspaceEditorID(),
				{ camera.x * Util::Units::GAME_UNIT_TO_M, camera.y * Util::Units::GAME_UNIT_TO_M });
			ImGui::TreePop();
		}
	}
}

void PhysicalSky::DrawCirrusSection()
{
	auto& cirrus = settings.cloudLayer.cirrus;

	ImGui::SetNextItemOpen(cirrus.enabled, ImGuiCond_FirstUseEver);
	if (ImGui::CollapsingHeader(T(TKEY("cirrus"), "Cirrus"), ImGuiTreeNodeFlags_SpanAvailWidth)) {
		Util::Text::WrappedSecondary("%s", T(TKEY("cloud_cirrus_desc"),
											   "The high ice-cloud veil. It is a separate layer with its own weather map and lighting."));
		CirrusMapManager::DrawSettings(cirrus, settings.cloudLayer.lighting, ndfTexManager);
	}
}

void PhysicalSky::DrawCloudMotionSection()
{
	auto& wind = settings.cloudLayer.wind;

	ImGui::SetNextItemOpen(false, ImGuiCond_FirstUseEver);
	if (ImGui::CollapsingHeader(T(TKEY("cloud_motion"), "Cloud Motion"), ImGuiTreeNodeFlags_SpanAvailWidth)) {
		Util::Text::WrappedSecondary("%s", T(TKEY("cloud_motion_desc"),
											   "How the weather pattern travels and evolves: X/Y velocity for direction and speed, development and disturbance for shape change."));

		const auto windVelocityTip = [] {
			Util::HoverTip(T(TKEY("cloud_wind_velocity_desc"), "Horizontal velocity in world X/Y axes. Scene transitions blend the components, including across direction changes. The resulting travel speed is capped at 80 m/s."));
		};
		ImGui::SliderFloat2(T(TKEY("cloud_low_wind_velocity"), "Low Cloud Velocity (X/Y)"), &wind.lowVelocity.x, -80.f, 80.f, "%.1f m/s", ImGuiSliderFlags_AlwaysClamp);
		windVelocityTip();
		ImGui::SliderFloat2(T(TKEY("cloud_high_wind_velocity"), "Middle / Cirrus Velocity (X/Y)"), &wind.highVelocity.x, -80.f, 80.f, "%.1f m/s", ImGuiSliderFlags_AlwaysClamp);
		windVelocityTip();
		ImGui::SliderFloat(T(TKEY("cloud_development"), "Development Speed"), &wind.development, 0.f, 1.f, "%.2f");
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", T(TKEY("cloud_development_desc"), "Controls internal low-cloud evolution. Zero freezes development while wind continues to carry the clouds."));
		ImGui::SliderFloat(T(TKEY("cloud_disturbance"), "Disturbance Strength"), &wind.disturbance, 0.f, 1.f, "%.2f");
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", T(TKEY("cloud_disturbance_desc"), "Controls local low-cloud deformation. High and low wind differences also produce a gradual cloud lean."));

		const auto speed = [](const float2& velocity) {
			return std::sqrt(velocity.x * velocity.x + velocity.y * velocity.y);
		};
		Util::Text::Secondary("%s  %.1f m/s     %s  %.1f m/s",
			T(TKEY("cloud_motion_low_speed"), "Low deck"), speed(wind.lowVelocity),
			T(TKEY("cloud_motion_high_speed"), "Middle / Cirrus"), speed(wind.highVelocity));
	}
}

void PhysicalSky::DrawCloudLightingSection()
{
	auto& lighting = settings.cloudLayer.lighting;

	ImGui::SetNextItemOpen(false, ImGuiCond_FirstUseEver);
	if (ImGui::CollapsingHeader(T(TKEY("cloud_lighting"), "Cloud Lighting"), ImGuiTreeNodeFlags_SpanAvailWidth)) {
		Util::Text::WrappedSecondary("%s", T(TKEY("cloud_lighting_method"), "Low clouds combine single scattering, energy-normalized local multiple scattering and ambient illumination. Albedo controls absorption and droplet size controls angular scattering. Cirrus uses a thin-layer approximation."));

		ImGui::SeparatorText(T(TKEY("cloud_lighting_intensity"), "Intensity & Transmission"));
		ImGui::SliderFloat(T(TKEY("cloud_brightness"), "Cloud Brightness"), &lighting.brightness, 0.f, 4.f, "%.3f");
		Util::HoverTip(T(TKEY("cloud_brightness_tooltip"), "Artistic multiplier on all light the clouds scatter: sunlight, multiple scattering and ambient. 1 keeps the physically based result; opacity is unchanged."));
		ImGui::SliderFloat(T(TKEY("cloud_sun_extinction"), "Directional Extinction Scale"), &lighting.sunExtinction, 0.f, 4.f, "%.3f");
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("cloud_sun_extinction_desc"), "Scales directional-light attenuation for single and multiple scattering, and cloud shadows. A value of one uses the medium extinction. Ambient transport uses the unscaled medium optical depth."));
		ImGui::SliderFloat(T(TKEY("cloud_view_extinction"), "Low Cloud View Extinction Scale"), &lighting.viewExtinction, 0.f, 4.f, "%.3f");
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("cloud_view_extinction_desc"), "Scales low-cloud opacity along the viewing ray and the corresponding scattering integral. A value of one uses the medium extinction. Light-path attenuation and cirrus are independent of this control."));

		ImGui::SeparatorText(T(TKEY("cloud_lighting_scattering"), "Scattering"));
		ImGui::SliderFloat(T(TKEY("cloud_droplet_diameter"), "Mean Water Droplet Diameter"), &lighting.dropletDiameter, 5.f, 50.f, "%.1f um", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("cloud_droplet_diameter_desc"), "Mean water-droplet diameter in micrometers for the normalized HG-Draine Mie approximation. Larger droplets concentrate the forward peak into a narrower angle. The fitted range is 5 to 50 micrometers. The phase determines direct angular scattering and the multiple-scattering transport coefficient."));
		ImGui::SliderFloat(T(TKEY("cloud_ms_strength"), "Multiple Scattering Strength"), &lighting.msStrength, 0.f, 2.f, "%.3f");
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("cloud_ms_strength_desc"), "Scales local multiple scattering. One uses the finite-cloud energy calibration. Zero shows single scattering and ambient illumination."));
		ImGui::SliderFloat(T(TKEY("cloud_ms_boundary_width"), "Multiple Scattering Boundary Width"), &lighting.msBoundaryWidth, 1.f, 200.f, "%.1f m", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("cloud_ms_boundary_width_desc"), "Width of the local cloud boundary profile in meters, limited to one quarter of the cloud thickness. Controls density-dependent energy retention and dark edges. Energy calibration accounts for absorption and escape."));
		ImGui::SliderFloat(T(TKEY("cloud_ms_albedo"), "Low Cloud Single Scattering Albedo"), &lighting.msAlbedo, 0.f, 0.9999f, "%.4f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("cloud_ms_albedo_desc"), "Fraction of extinction caused by scattering rather than absorption. Applies to low-cloud single scattering, multiple scattering and ambient illumination. Values near one describe weakly absorbing water droplets."));

		ImGui::SeparatorText(T(TKEY("cloud_lighting_ambient"), "Sky & Ground Light"));
		ImGui::SliderFloat(T(TKEY("cloud_ambient_strength"), "Ambient Response Strength"), &lighting.ambientStrength, 0.f, 8.f, "%.3f");
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("cloud_shared_ambient_desc"), "Sky and ground radiance propagate through a directional cloud volume. Scattering follows droplet size and albedo; cloud density controls occlusion. Ground radiance comes from the reflection cubemap bottom face, with atmospheric transport and a directional ambient fallback. Strength 1 uses the medium response. The light field updates progressively. Cirrus uses its thin-layer response."));

		if (ImGui::TreeNode(T(TKEY("cloud_source_details"), "Low Cloud Source Integration"))) {
			const auto scatterDensityTip = [] {
				Util::HoverTip(T(TKEY("cloud_source_desc"), "Below the threshold, the directional-light scattering step is scaled by (medium extinction / threshold) raised to Power, an artistic suppression of thin edges. View opacity, ambient and diffuse lighting use the full step. The threshold is measured before View Extinction Scale."));
			};
			ImGui::SliderFloat(T(TKEY("cloud_scatter_density_threshold"), "Scattering Density Threshold"), &lighting.scatterDensityThreshold, 0.001f, 1.f, "%.3f 1/m");
			scatterDensityTip();
			ImGui::SliderFloat(T(TKEY("cloud_scatter_density_power"), "Scattering Density Power"), &lighting.scatterDensityPower, 0.01f, 4.f, "%.3f");
			scatterDensityTip();
			ImGui::TreePop();
		}

		if (!SceneWidgetInterceptor::IsArmed()) {
			ImGui::Spacing();
			if (Util::Button(T(TKEY("cloud_lighting_reset"), "Reset Cloud Lighting"), { -FLT_MIN, 0 })) {
				lighting = {};
				volMainHistoryValid = false;
			}
		}
	}
}

void PhysicalSky::DrawCloudQualitySection()
{
	if (SceneWidgetInterceptor::IsArmed())
		return;

	ImGui::SetNextItemOpen(false, ImGuiCond_FirstUseEver);
	if (ImGui::CollapsingHeader(T(TKEY("cloud_quality"), "Quality & Performance"), ImGuiTreeNodeFlags_SpanAvailWidth)) {
		Util::Text::WrappedSecondary("%s", T(TKEY("cloud_quality_desc"),
											   "Global rendering cost. A shorter ray or shadow range and a larger march step cost less; smaller steps keep more detail at a higher cost."));
		// The section returns early while a Scene Manager replica borrows this panel, since presets write several settings at once.
		if (ImGui::BeginTable("CloudQualityPresets", 3)) {
			const auto drawPresetButton = [this](const char* label, const CloudQualityPreset& preset) {
				ImGui::TableNextColumn();
				if (Util::Button(label, { -1, 0 })) {
					settings.rayMarchRange = preset.rayMarchRange;
					settings.shadowVolumeRange = preset.shadowVolumeRange;
					settings.marchStepScale = preset.marchStepScale;
					settings.cloudBlurRadius = preset.cloudBlurRadius;
					settings.cloudAmbientSHOnly = preset.cloudAmbientSHOnly;
					settings.cloudHalfResTrace = preset.cloudHalfResTrace;
					settings.cloudFastReconstruction = preset.cloudFastReconstruction;
					settings.cloudCascadeShadows = preset.cloudCascadeShadows;
				}
				if (auto _tt = Util::HoverTooltipWrapper())
					ImGui::Text(T(TKEY("cloud_quality_preset_tooltip"), "Ray March Range: %.1f km\nShadow Volume Range: %.1f km\nCloud March Step Scale: %.2f\nCloud Blur Radius: %d px"),
						preset.rayMarchRange, preset.shadowVolumeRange, preset.marchStepScale, preset.cloudBlurRadius);
			};
			drawPresetButton(T(TKEY("cloud_quality_low"), "Low"), kCloudQualityLow);
			drawPresetButton(T(TKEY("cloud_quality_medium"), "Medium"), kCloudQualityMedium);
			drawPresetButton(T(TKEY("cloud_quality_high"), "High"), kCloudQualityHigh);
			ImGui::EndTable();
		}

		ImGui::Checkbox(T(TKEY("cloud_ambient_sh_only"), "Approximate Ambient Occlusion"), &settings.cloudAmbientSHOnly);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("cloud_ambient_sh_only_desc"), "Use sky spherical harmonics and a local density estimate for ambient shading. Large clouds lose some interior shadowing and light bounce."));
		ImGui::Checkbox(T(TKEY("cloud_half_res_trace"), "Half-Resolution Cloud Trace"), &settings.cloudHalfResTrace);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("cloud_half_res_trace_desc"), "Trace one ray per 8x8 pixel block each frame. Thin cloud edges and silhouettes resolve less precisely."));
		ImGui::Checkbox(T(TKEY("cloud_fast_reconstruction"), "Fast Cloud Reconstruction"), &settings.cloudFastReconstruction);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("cloud_fast_reconstruction_desc"), "Simplify temporal reconstruction and use a four-sample filter at a 2 px blur radius. Moving cloud edges may trail or soften."));
		ImGui::Checkbox(T(TKEY("cloud_cascade_shadows"), "Scene Shadows on Clouds"), &settings.cloudCascadeShadows);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("cloud_cascade_shadows_desc"), "Sample the directional shadow map so nearby objects shadow low clouds. Terrain shadows still apply when off."));

		ImGui::SliderFloat(T(TKEY("ray_march_range"), "Ray March Range"), &settings.rayMarchRange, 1.f, 64.f, "%.1f km");
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", T(TKEY("ray_march_range_desc"), "Maximum low-cloud distance from the camera, including clear space before and between clouds."));
		ImGui::SliderFloat(T(TKEY("shadow_volume_range"), "Shadow Volume Range"), &settings.shadowVolumeRange, 1.f, 16.f, "%.1f km");
		Util::HoverTip(T(TKEY("shadow_volume_range_tooltip"), "Horizontal reach of the cloud shadow volume around the camera. Its resolution is fixed, so a larger range shadows farther clouds and ground with less detail."));
		ImGui::SliderFloat(T(TKEY("cloud_march_step_scale"), "Cloud March Step Scale"), &settings.marchStepScale, 0.125f, 2.f, "%.3f", ImGuiSliderFlags_Logarithmic);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("cloud_march_step_scale_desc"), "Step length multiplier. Larger steps cost less and lose thin detail; smaller steps cost more and resolve thin detail."));
		ImGui::SliderInt(T(TKEY("cloud_blur_radius"), "Cloud Blur Radius"), &settings.cloudBlurRadius, 0, 2, "%d px", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextWrapped("%s", T(TKEY("cloud_blur_radius_desc"), "Final blur radius in internal rendering pixels, adjusted by cloud distance. 0 skips the blur pass; 2 gives the widest blur."));
	}
}

void PhysicalSky::DrawVanillaCloudSection()
{
	const bool scene = SceneWidgetInterceptor::IsArmed();

	ImGui::SetNextItemOpen(!settings.enableVolumetricClouds, ImGuiCond_FirstUseEver);
	if (ImGui::CollapsingHeader(T(TKEY("cloud_vanilla"), "Vanilla Clouds"), ImGuiTreeNodeFlags_SpanAvailWidth)) {
		Util::Text::WrappedSecondary("%s", T(TKEY("cloud_vanilla_desc"),
											   "The original cloud geometry. Its relighting keeps the vanilla silhouette while Physical Sky supplies the light."));
		ImGui::Checkbox(T(TKEY("enable_vanilla_clouds"), "Enable Vanilla Clouds"), &settings.enableVanillaClouds);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", T(TKEY("enable_vanilla_clouds_tooltip"), "Enable vanilla cloud geometry rendering with Physical Sky relighting."));

		if (!scene) {
			ImGui::BeginDisabled(!settings.enableVanillaClouds);
			ImGui::SliderFloat(T(TKEY("vanilla_mix"), "Vanilla Mix"), &settings.cloudOriginalMix, 0.f, 2.f, "%.2f");
			Util::HoverTip(T(TKEY("cloud_vanilla_mix_tooltip"), "How much of the vanilla cloud texture's own color is kept underneath the relighting."));
			ImGui::SliderFloat(T(TKEY("relight_mix"), "Relight Mix"), &settings.cloudRelightMix, 0.f, 2.f, "%.2f");
			Util::HoverTip(T(TKEY("cloud_relight_mix_tooltip"), "Strength of the Physical Sky sunlight, silver lining and sky ambient added to vanilla clouds."));
			ImGui::SliderFloat(T(TKEY("silver_lining_accent"), "Silver Lining Accent"), &settings.silverLiningMix, 0.f, 1.f, "%.2f");
			Util::HoverTip(T(TKEY("silver_lining_accent_tooltip"), "Strength of the bright forward-scattered rim on thin cloud edges when a cloud is backlit by the sun or a moon."));
			ImGui::SliderFloat(T(TKEY("silver_lining_spread"), "Silver Lining Spread"), &settings.silverLiningSpread, -0.99f, 0.99f, "%.2f");
			Util::HoverTip(T(TKEY("silver_lining_spread_tooltip"), "Which parts of the cloud get the silver lining. Positive values extend it into thicker cloud; negative values keep it to the thinnest edges."));
			ImGui::EndDisabled();
		} else {
			Util::Text::WrappedSecondary("%s", T(TKEY("cloud_vanilla_scene_scope"),
												   "Relighting mixes are global. Interior and location pages can switch vanilla clouds; weather and time-of-day pages blend cloud density instead."));
		}
	}
}

#undef I18N_KEY_PREFIX
