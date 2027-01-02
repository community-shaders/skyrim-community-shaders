#include "DynamicCubemaps.h"
#include "Snapshot/CoreFrame.h"
#include "Snapshot/EngineReads.h"

#include <DirectXTex.h>
#include <array>
#include <cstring>

#include "DynamicCubemaps/DynamicCubemapsPasses.h"
#include "I18n/I18n.h"
#include "LinearLighting.h"
#include "Snapshot/Publication.h"
#include "State.h"
#include "Utils/GpuBlock.h"
#include "Utils/Serialize.h"

DynamicCubemaps::DynamicCubemaps()
{
	CS_BIND_SETTINGS("DynamicCubemaps", settings, EnabledSSR);
}

namespace
{
	using CubemapsCpu = DynamicCubemaps::Settings;
	using CubemapsGpu = DynamicCubemaps::GpuSettings;

	using CubemapsGpuBlock = CS::GpuBlock<CubemapsGpu,
		CS::GpuField<&CubemapsCpu::EnabledCreator, &CubemapsGpu::EnabledCreator>,
		CS::GpuField<&CubemapsCpu::EnabledSSR, &CubemapsGpu::EnabledSSR>,
		CS::GpuColour<&CubemapsCpu::CubemapColor, &CubemapsGpu::CubemapColor>>;
}

DynamicCubemaps::GpuSettings DynamicCubemaps::GetCommonBufferData() const
{
	return CubemapsGpuBlock::Fill(settings, [](float* a_colour) { globals::features::linearLighting.SRGBToWorking(a_colour); });
}

#define I18N_KEY_PREFIX "feature.dynamic_cubemaps."

constexpr auto MIPLEVELS = 9;

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	DynamicCubemaps::Settings,
	EnabledSSR,
	EnabledCreator);

void DynamicCubemaps::DrawSettings()
{
	Util::Checkbox(T(TKEY("enable_ssr"), "Enable Screen Space Reflections"), settings.EnabledSSR);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("enable_ssr_tooltip"), "Enable Screen Space Reflections on Water"));
	}

	ImGui::SeparatorText(T(TKEY("dynamic_cubemap_creator"), "Dynamic Cubemap Creator"));
	ImGui::Text("%s", T(TKEY("creator_info"), "You must enable creator mode by adding the shader define CREATOR"));
	ImGui::Checkbox(T(TKEY("enable_creator"), "Enable Creator"), reinterpret_cast<bool*>(&settings.EnabledCreator));
	if (settings.EnabledCreator) {
		ImGui::ColorEdit3(T(TKEY("color"), "Color"), reinterpret_cast<float*>(&settings.CubemapColor));
		ImGui::SliderFloat(T(TKEY("roughness"), "Roughness"), &settings.CubemapColor.w, 0.0f, 1.0f, "%.2f");
		if (Util::Button(T(TKEY("export"), "Export"))) {
			struct PixelData
			{
				uint8_t r, g, b, a;
			};
			const PixelData colorPixel{ (uint8_t)((settings.CubemapColor.x * 255.0f) + 0.5f),
				(uint8_t)((settings.CubemapColor.y * 255.0f) + 0.5f),
				(uint8_t)((settings.CubemapColor.z * 255.0f) + 0.5f),
				std::min((uint8_t)254u, (uint8_t)((settings.CubemapColor.w * 255.0f) + 0.5f)) };

			DirectX::ScratchImage image;

			try {
				DX::ThrowIfFailed(image.InitializeCube(DXGI_FORMAT_R8G8B8A8_UNORM, 1, 1, 1, 1));
				// The first face holds the colour, and the rest stay empty.
				std::memset(image.GetPixels(), 0, image.GetPixelsSize());
				std::memcpy(image.GetImage(0, 0, 0)->pixels, &colorPixel, sizeof(colorPixel));

				if (std::filesystem::create_directories(defaultDynamicCubeMapSavePath)) {
					logger::info("Missing DynamicCubeMap Creator directory created: {}", defaultDynamicCubeMapSavePath);
				}

				std::filesystem::path DynamicCubeMapSavePath = defaultDynamicCubeMapSavePath;
				std::filesystem::path filename(std::format("R{:03d}G{:03d}B{:03d}A{:03d}.dds", colorPixel.r, colorPixel.g, colorPixel.b, colorPixel.a));
				DynamicCubeMapSavePath /= filename;

				if (std::filesystem::exists(DynamicCubeMapSavePath)) {
					logger::info("DynamicCubeMap Creator file for {} already exists, skipping.", filename.string());
				} else {
					DX::ThrowIfFailed(SaveToDDSFile(image.GetImages(), image.GetImageCount(), image.GetMetadata(), DirectX::DDS_FLAGS::DDS_FLAGS_NONE, DynamicCubeMapSavePath.c_str()));
					logger::info("DynamicCubeMap Creator file for {} written", filename.string());
				}

			} catch (const std::exception& e) {
				logger::error("Failed in DynamicCubeMap Creator file: {} {}", defaultDynamicCubeMapSavePath, e.what());
			}
		}
	}
}

void DynamicCubemaps::LoadSettings(json& o_json)
{
	settings = o_json;
	if (auto it = o_json.find("CubemapColor"); it != o_json.end() && it->is_array() && it->size() == 4) {
		auto& color = settings.CubemapColor;
		it->get_to(color);
		color.x = std::clamp(color.x, 0.0f, 1.0f);
		color.y = std::clamp(color.y, 0.0f, 1.0f);
		color.z = std::clamp(color.z, 0.0f, 1.0f);
		color.w = std::clamp(color.w, 0.0f, 1.0f);
	}
}

void DynamicCubemaps::SaveSettings(json& o_json)
{
	o_json = settings;
	o_json["CubemapColor"] = settings.CubemapColor;
}

void DynamicCubemaps::RestoreDefaultSettings()
{
	settings = {};
}

void DynamicCubemaps::DataLoaded()
{
	MenuOpenCloseEventHandler::Register();
}

RE::BSEventNotifyControl MenuOpenCloseEventHandler::ProcessEvent(const RE::MenuOpenCloseEvent* a_event, RE::BSTEventSource<RE::MenuOpenCloseEvent>*)
{
	// When entering a new cell, reset the capture
	if (a_event->menuName == RE::LoadingMenu::MENU_NAME) {
		if (!a_event->opening) {
			auto& dynamicCubemaps = globals::features::dynamicCubemaps;
			dynamicCubemaps.resetCapture[0] = true;
			dynamicCubemaps.resetCapture[1] = true;
		}
	}
	return RE::BSEventNotifyControl::kContinue;
}

bool MenuOpenCloseEventHandler::Register()
{
	static MenuOpenCloseEventHandler singleton;
	auto ui = CS_ENGINE_READ(UI, globals::game::ui);

	if (!ui) {
		logger::error("UI event source not found");
		return false;
	}

	ui->GetEventSource<RE::MenuOpenCloseEvent>()->AddEventSink(&singleton);

	logger::info("Registered {}", typeid(singleton).name());

	return true;
}

void DynamicCubemaps::ClearShaderCache()
{
	resetCapture[0] = resetCapture[1] = true;
	cubemapValid[0] = cubemapValid[1] = false;
	nextUpdate = {};
	DynamicCubemapsPasses::Get().ClearShaderCache();
}

DynamicCubemaps::UpdateCubemapCB DynamicCubemaps::CaptureConstants(UpdateStep& a_step)
{
	const uint index = a_step.reflections ? 1 : 0;

	UpdateCubemapCB updateData{};

	updateData.CameraPreviousPosAdjust = cameraPreviousPosAdjust[index];
	updateData.CaptureIndex = index;
	// Game time: a repeated snapshot adds nothing to the capture's blend, a dropped one adds all its time.
	updateData.CaptureDeltaTime = std::max(0.0f, globals::state->Timer() - previousCaptureTime[index]);
	resetTaken[index] |= resetCapture[index].exchange(false);
	updateData.ResetCapture = resetTaken[index];

	const auto eyePosition = Util::GetEyePosition();
	a_step.captureTime = globals::state->Timer();
	a_step.captureEye = float3{ eyePosition.x, eyePosition.y, eyePosition.z };
	return updateData;
}

void DynamicCubemaps::StepDone(const UpdateStep& a_step)
{
	nextUpdate = a_step.next;
	const uint index = a_step.reflections ? 1 : 0;
	if (a_step.capture) {
		resetTaken[index] = false;
		previousCaptureTime[index] = a_step.captureTime;
		cameraPreviousPosAdjust[index] = a_step.captureEye;
	}
	if (a_step.publish)
		cubemapValid[index] = true;
}

void DynamicCubemaps::BeginUpdate()
{
	// Reset capture when game time jumps (wait menu, timescale changes, console commands)
	if (const auto& snapshot = Snapshot::Current()) {
		float currentHoursPassed = snapshot->gameDaysPassed * 24.0f;
		float hoursPassedDiff = std::abs(currentHoursPassed - previousHoursPassed);
		previousHoursPassed = currentHoursPassed;

		if (hoursPassedDiff >= 0.01f) {  // ~36 seconds game time
			resetCapture[0] = true;
			resetCapture[1] = true;
		}
	}
}

DynamicCubemaps::UpdateStep DynamicCubemaps::NextUpdateStep() const
{
	// Each frame filters the mips from its entry to the next one's.
	static constexpr std::array<uint32_t, 4> kIrradianceStart{ 1, 2, MIPLEVELS - 1, MIPLEVELS };
	const auto [reflections, frame] = nextUpdate;
	const bool last = frame == kIrradianceStart.size() - 2;
	return { .reflections = reflections,
		.capture = frame == 0,
		.irradianceStart = kIrradianceStart[frame],
		.irradianceEnd = kIrradianceStart[frame + 1],
		.publish = last,
		// The reflections cubemap takes its turn while something uses it.
		.next = last ? UpdatePosition{ .reflections = !reflections && activeReflections } : UpdatePosition{ reflections, frame + 1 } };
}

void DynamicCubemaps::PostDeferred()
{
	boundReflectionsId = !cubemapValid[activeReflections ? 1 : 0] ? std::string_view{} :
	                     activeReflections                        ? DynamicCubemapsPasses::kEnvReflectionsBC6HId :
	                                                                DynamicCubemapsPasses::kEnvBC6HId;
}

void DynamicCubemaps::SetupResources()
{
	DynamicCubemapsPasses::Get().Setup();
}

void DynamicCubemaps::Reset()
{
	// The reflection faces set activeReflections, once per snapshot. A repeated render draws none, so it keeps the choice of its
	// snapshot's first render. Otherwise each repeat switched the reflections capture to the fake one (no sky), and the water's
	// reflections flickered between the two cubemaps.
	if (Snapshot::Render().repeat)
		return;
	activeReflections = globals::state->activeReflections;

	fakeReflections = activeReflections && Snapshot::Core().hideSky;

	if (!activeReflections && !Util::IsInterior()) {
		activeReflections = true;
		fakeReflections = true;
	}
}
#undef I18N_KEY_PREFIX
