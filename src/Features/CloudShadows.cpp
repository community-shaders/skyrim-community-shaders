#include "CloudShadows.h"
#include "Snapshot/CoreFrame.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/Publication.h"

#include "../I18n/I18n.h"
#include "Effects11.h"
#include "Effects11/SettingManager.h"
#include "Features/CloudShadows/CloudShadowsPasses.h"
#include "Globals.h"
#include "Utils/D3D.h"

#include <bit>

#define I18N_KEY_PREFIX "feature.cloud_shadows."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	CloudShadows::Settings,
	Opacity)

void CloudShadows::DrawSettings()
{
	const bool managedByEffects11 = globals::features::effects11.OwnsFeature(E11Handoff::Feature::CloudShadows);
	const Util::LockedSection enbLock(managedByEffects11,
		T("common.settings_managed_by_enb", "This setting is managed by Effects 11."));
	Util::DefaultsWhileActive<Settings> shownSettings(settings, managedByEffects11);
	auto& settings = shownSettings.Shown();  // hides the member

	ImGui::SliderFloat(T(TKEY("opacity"), "Opacity"), &settings.Opacity, 0.0f, 4.0f, "%.1f");
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("opacity_tooltip"),
							  "Higher values make cloud shadows darker."));
	}
}

#undef I18N_KEY_PREFIX

void CloudShadows::LoadSettings(json& o_json)
{
	settings = o_json;
}

void CloudShadows::SaveSettings(json& o_json)
{
	o_json = settings;
}

void CloudShadows::RestoreDefaultSettings()
{
	settings = {};
}

CloudShadows::GpuSettings CloudShadows::GetCommonBufferData()
{
	if (!loaded)
		return { .opacity = settings.Opacity };

	const bool managedByEffects11 = globals::features::effects11.OwnsFeature(E11Handoff::Feature::CloudShadows);
	GpuSettings data{ .opacity = settings.Opacity, .occlusionCurrent = OcclusionCurrent() ? 1.0f : 0.0f };

	if (managedByEffects11) {
		auto& settingManager = SettingManager::GetSingleton();
		if (settingManager.GetValue<bool>("EnableCloudShadows", "EFFECT")) {
			data.opacity = settingManager.GetInterpolatedTimeOfDayValue("Amount", "CLOUDSHADOWS");
		} else {
			data.opacity = 0.0f;
		}
	}

	return data;
}

void CloudShadows::NoteFaceClouds(std::uint32_t a_face, std::uint32_t a_layers)
{
	faceLayers[a_face] = a_layers;
	// Without clouds the capture window runs out, so nothing reads the cubemap of all clouds.
	if (!a_layers)
		return;
	captureWindow.Record(CaptureFrame());
	occlusionChanged = true;
}

int CloudShadows::SelfShadowLayer(int a_layer) const
{
	std::uint32_t held = 0xFFFFFFFFu >> (kMaxCloudLayers - 1 - a_layer);
	for (const auto layers : faceLayers)
		held &= layers;
	return std::bit_width(held) - 1;
}

void CloudShadows::Capture(Snapshot::Builder& a_builder)
{
	if (!globals::features::cloudShadows.loaded)
		return;
	Block block{};
	if (const auto* sky = CS_ENGINE_READ(Sky, globals::game::sky)) {
		block.climate = sky->currentClimate != nullptr;
		if (const auto* clouds = sky->clouds) {
			// Slots past numLayers can still hold a previous weather's cloud geometry
			block.layerCount = static_cast<std::uint32_t>(std::min(static_cast<int>(clouds->numLayers), kMaxCloudLayers));
			for (std::uint32_t i = 0; i < block.layerCount; ++i)
				block.layers[i] = Snapshot::EngineRef(clouds->clouds[i].get());
		}
	}
	a_builder.Set(block);
}

int CloudShadows::FindCloudLayer(const void* a_geometry)
{
	const Block* frame = Snapshot::CurrentBlock<Block>();
	if (!frame)
		return -1;
	for (std::uint32_t i = 0; i < frame->layerCount; i++) {
		if (frame->layers[i].Names(a_geometry))
			return static_cast<int>(i);
	}
	return -1;
}

int CloudShadows::CloudLayerOfDraw(std::uint32_t a_skyObjectType, const void* a_geometry)
{
	if (static_cast<RE::BSSkyShaderProperty::SkyObject>(a_skyObjectType) != RE::BSSkyShaderProperty::SkyObject::SO_CLOUDS)
		return -1;

	const int layer = FindCloudLayer(a_geometry);
	if (layer >= 0)
		occlusionClearedWithoutClouds = false;
	return layer;
}

void CloudShadows::ReflectionsPrepass()
{
	if (frameChecker.IsNewFrame()) {
		const Block* frame = Snapshot::CurrentBlock<Block>();
		if (!frame || !Snapshot::Core().fullSky || !frame->climate)
			return;

		// No cloud layer draws, so nothing would overwrite the last weather's occlusion
		if (frame->layerCount == 0) {
			if (!std::exchange(occlusionClearedWithoutClouds, true)) {
				CloudShadowsPasses::Get().QueueClear();
				faceLayers.fill(0);
				occlusionChanged = true;
			}
		} else {
			occlusionClearedWithoutClouds = false;
			CloudShadowsPasses::Get().CancelClear();
		}

		// Nothing reads the occlusion cubemap while the window is not current.
		if (occlusionChanged && captureWindow.IsCurrent(CaptureFrame())) {
			CloudShadowsPasses::Get().QueueOcclusionCopy();
			captureWindow.Copied();
			occlusionChanged = false;
		}
	}
}

uint32_t CloudShadows::CaptureFrame()
{
	// The faces are drawn once a game update. Repeated renders draw none.
	const auto& render = Snapshot::Render();
	if (std::exchange(captureFrameRender, render.frame) != render.frame && !render.repeat)
		++captureFrame;
	return captureFrame;
}

void CloudShadows::PostPostLoad()
{
	Snapshot::RegisterCapture(&CloudShadows::Capture);
}

void CloudShadows::SetupResources()
{
	D3D11_TEXTURE2D_DESC reflections{};
	REX::W32::AsReal(CS_ENGINE_READ(Renderer, globals::game::renderer)->GetRendererData().cubemapRenderTargets[RE::RENDER_TARGET_CUBEMAP::kREFLECTIONS].texture)->GetDesc(&reflections);
	CloudShadowsPasses::Get().Setup(reflections);
}
