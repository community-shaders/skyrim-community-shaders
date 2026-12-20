#include "Upscaling.h"
#include "DrawcallLimitFix.h"
#include "GpuFrameTimer.h"
#include "RenderGraph/Frame/PostChain.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/FrameCamera.h"
#include "Snapshot/Publication.h"

#include "../I18n/I18n.h"
#include "Deferred.h"
#include "DxvkLoader.h"
#include "Features/Effects11/D3D11StateBackup.h"
#include "HDRDisplay.h"
#include "Hooks.h"
#include "ScreenshotFeature.h"
#include "State.h"
#include "Testing/Testing.h"
#include "Upscaling/DXVKInterop.h"
#include "Upscaling/DxvkPresenter.h"
#include "RenderGraph/FrameAnchors.h"
#include "RenderGraph/Frame/Declare.h"
#include "RenderGraph/Frame/FrameDriver.h"
#include "RenderGraph/Frame/Variables.h"
#include "EngineFixes/AutoDynamicResolutionFix.h"
#include "RenderGraph/Mode.h"
#include "RenderGraph/Native/Native.h"
#include "EnginePorts/Scaleform/Scaleform.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "RenderGraph/RenderGraphRuntime.h"
#include "Utils/Switches.h"
#include "Upscaling/FrameGenController.h"
#include "Upscaling/ORGUpscaling.h"
#include "Upscaling/PresentationRevision.h"
#include "Upscaling/Streamline.h"
#include "Utils/Game.h"
#include "Utils/UI.h"
#include "Utils/ImportCallSites.h"
#include "Utils/VersionedRelocation.h"
#include <Windows.h>
#include <algorithm>
#include <cfloat>
#include <cmath>
#include <format>
#include <nlohmann/json.hpp>

#include "Features/PostProcessing.h"
#include "FlickerScope/FlickerScope.h"

#define I18N_KEY_PREFIX "feature.upscaling."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	Upscaling::Settings,
	upscaleMethod,
	upscaleMethodNoDLSS,
	qualityMode,
	sharpnessFSR,
	reflexEnabled,
	reflexBoost,
	reflexLowLatencyMode,
	reflexLowLatencyBoost,
	frameGeneration,
	frameGenMethod,
	frameGenMultiplier,
	dlssgDynamic,
	fgShowOnlyGenerated,
	fgDebugView,
	fgDebugTearLines,
	fgDebugPacingLines,
	hardwareDefaultsApplied,
	vsync,
	frameRateLimitDivisor);

decltype(&D3D11CreateDeviceAndSwapChain) ptrD3D11CreateDeviceAndSwapChainUpscaling;

HRESULT WINAPI hk_D3D11CreateDeviceAndSwapChainUpscaling(
	IDXGIAdapter* pAdapter,
	D3D_DRIVER_TYPE DriverType,
	HMODULE Software,
	UINT Flags,
	[[maybe_unused]] const D3D_FEATURE_LEVEL* pFeatureLevels,
	[[maybe_unused]] UINT FeatureLevels,
	UINT SDKVersion,
	DXGI_SWAP_CHAIN_DESC* pSwapChainDesc,
	IDXGISwapChain** ppSwapChain,
	ID3D11Device** ppDevice,
	D3D_FEATURE_LEVEL* pFeatureLevel,
	ID3D11DeviceContext** ppImmediateContext)
{
	RenderGraph::Engine::Native::NoteDeviceCreationCaller(_ReturnAddress());
	DXGI_ADAPTER_DESC adapterDesc;
	pAdapter->GetDesc(&adapterDesc);
	globals::state->SetAdapterDescription(adapterDesc.Description);
	logger::info("[Display] The game creates its device on {}", Util::WStringToString(adapterDesc.Description));

	auto& upscaling = globals::features::upscaling;

	// FLIP_DISCARD requires BufferCount >= 2 and a flip-model-compatible (non-sRGB) format.
	pSwapChainDesc->SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
	if (pSwapChainDesc->BufferCount < 2)
		pSwapChainDesc->BufferCount = 2;

	if (globals::features::hdrDisplay.loaded) {
		logger::info("[Upscaling] Upgrading swap chain format from {} to R10G10B10A2_UNORM for HDR", static_cast<int>(pSwapChainDesc->BufferDesc.Format));
		pSwapChainDesc->BufferDesc.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
	} else if (pSwapChainDesc->BufferDesc.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) {
		pSwapChainDesc->BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
	} else if (pSwapChainDesc->BufferDesc.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) {
		pSwapChainDesc->BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	}

	auto refreshRate = Upscaling::GetRefreshRate(pSwapChainDesc->OutputWindow);
	upscaling.refreshRate = refreshRate;

	upscaling.isWindowed = pSwapChainDesc->Windowed;

	const D3D_FEATURE_LEVEL featureLevel = D3D_FEATURE_LEVEL_11_1;

	// CS_ORG_NATIVE=1: no D3D11 device. Hooks.cpp leaves device creation to this hook while Upscaling is loaded, so native mode's
	// device and swap chain are made here as they are there.
	if (RenderGraph::Engine::Native::Requested()) {
		if (globals::features::hdrDisplay.loaded)
			HDRDisplay::wasExclusiveFullscreen = !pSwapChainDesc->Windowed;
		return RenderGraph::Engine::Native::CreateDeviceAndSwapChain(pAdapter, pSwapChainDesc, ppSwapChain, ppDevice, pFeatureLevel, ppImmediateContext);
	}

	const HRESULT hr = ptrD3D11CreateDeviceAndSwapChainUpscaling(pAdapter,
		DriverType,
		Software,
		Flags,
		&featureLevel,
		1,
		SDKVersion,
		pSwapChainDesc,
		ppSwapChain,
		ppDevice,
		pFeatureLevel,
		ppImmediateContext);
	Hooks::RequireDevice(hr, adapterDesc.Description);
	return hr;
}

Upscaling::Upscaling()
{
	settings.upscaleMethod.Bind(CS::SettingRegistry::Declare("Upscaling.upscaleMethod"));
	settings.upscaleMethodNoDLSS.Bind(CS::SettingRegistry::Declare("Upscaling.upscaleMethodNoDLSS"));
	settings.qualityMode.Bind(CS::SettingRegistry::Declare("Upscaling.qualityMode"));
	settings.frameGeneration.Bind(CS::SettingRegistry::Declare("Upscaling.frameGeneration"));
	settings.frameGenMethod.Bind(CS::SettingRegistry::Declare("Upscaling.frameGenMethod"));
	settings.frameGenMultiplier.Bind(CS::SettingRegistry::Declare("Upscaling.frameGenMultiplier"));
}

namespace
{
	/** @brief Whether the frame takes its upscaling values from the adopted frame revision: the render graph runs revisions. */
	bool FollowsRevisions()
	{
		return RenderGraph::Frame::Driver::Installed() && RenderGraphRuntime::Get().IsActive();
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
	const std::vector<const char*> onOff = { "Off", "On" };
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
		// SL-VSYNC-011, as the Streamline sample does it: DLSS-G reports whether vsync is usable
		// while generating, and the toggle is disabled and shown as off only when it says no --
		// rather than assuming DLSS-G always precludes it.
		const bool vsyncForcedOff = IsFrameGenerationActive() && GetFrameGenMethod() == FrameGenMethod::kDLSSG &&
		                            !Streamline::GetSingleton()->IsDLSSGVsyncSupported();
		if (vsyncForcedOff) {
			bool effectiveVsync = false;
			DrawToggleStepper(T(TKEY("vsync"), "Vertical Synchronisation"), &effectiveVsync, /*disabled=*/true);
			ImGui::SameLine();
			ImGui::TextDisabled("%s", T(TKEY("vsync_dlssg"), "(forced off by DLSS-G)"));
		} else {
			DrawToggleStepper(T(TKEY("vsync"), "Vertical Synchronisation"), &settings.vsync);
		}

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

		const int maxSel = static_cast<int>(divisorOptions.size()) - 1;
		const int effective = ResolveFrameRateDivisor(settings.frameRateLimitDivisor, refresh);
		int sel = 0;
		for (int i = 0; i <= maxSel; ++i) {
			if (divisorOptions[i] == effective)
				sel = i;
		}
		DrawStepper(T(TKEY("frame_rate"), "Frame Rate"), &sel, fpsLabels);
		settings.frameRateLimitDivisor = divisorOptions[std::clamp(sel, 0, maxSel)];
	}

	ImGui::SeparatorText(T(TKEY("upscaling_header"), "Upscaling"));
	{
		std::vector<const char*>   techLabels = { "Off", T(TKEY("method_taa"), "TAA"), "FSR" };
		std::vector<UpscaleMethod> techMethods = { UpscaleMethod::kNONE, UpscaleMethod::kTAA, UpscaleMethod::kFSR };
		if (xessAvailable) {
			techLabels.push_back("XeSS");
			techMethods.push_back(UpscaleMethod::kXeSS);
		}
		if (dlssAvailable) {
			techLabels.push_back("DLSS");
			techMethods.push_back(UpscaleMethod::kDLSS);
		}

		int techIdx = 0;
		for (int i = 0; i < static_cast<int>(techMethods.size()); ++i)
			if (settings.upscaleMethod == (uint)techMethods[i])
				techIdx = i;
		if (DrawStepper(T(TKEY("upscaling_technique"), "Upscaling Technique"), &techIdx, techLabels))
			selectUpscaler(techMethods[std::clamp(techIdx, 0, static_cast<int>(techMethods.size()) - 1)]);

		// System D3D11 runs FSR without Streamline, so only DLSS is lost there.
		if (streamline->IsUnavailable() && !streamline->IsD3D11())
			ImGui::TextDisabled("%s", T(TKEY("sl_unavailable_note"), "Streamline could not be loaded - upscalers and frame generation are unavailable"));

		const UpscaleMethod cur = (UpscaleMethod)settings.upscaleMethod.Get();
		const bool hasPreset = (cur == UpscaleMethod::kFSR || cur == UpscaleMethod::kXeSS || cur == UpscaleMethod::kDLSS);
		if (hasPreset) {
			const std::vector<const char*> presets = {
				T(TKEY("preset_native"), "Native"),
				T(TKEY("preset_quality"), "Quality"),
				T(TKEY("preset_balanced"), "Balanced"),
				T(TKEY("preset_performance"), "Performance"),
				T(TKEY("preset_ultra_performance"), "Ultra Performance"),
			};
			int pIdx = std::clamp((int)settings.qualityMode, 0, 4);
			if (DrawStepper(T(TKEY("upscale_preset"), "Upscale Preset"), &pIdx, presets))
				settings.qualityMode = (uint)std::clamp(pIdx, 0, 4);

			if (cur == UpscaleMethod::kFSR)
				ImGui::SliderFloat(T(TKEY("sharpness"), "Sharpness"), &settings.sharpnessFSR, 0.0f, 1.0f, "%.1f");

			// XeSS reaches its advertised quality only on Intel Arc, where it runs on XMX units.
			// On any other GPU it silently uses the DP4a fallback, which resolves noticeably softer
			// than FSR at the same preset. Users reasonably read that as the upscaler being broken.
			if (cur == UpscaleMethod::kXeSS && !streamline->IsXeSSHardwareAccelerated()) {
				ImGui::TextWrapped("%s", T(TKEY("xess_dp4a_note"),
					"XeSS is running its DP4a fallback: hardware acceleration needs an Intel Arc GPU. "
					"Expect a softer image than FSR at the same preset."));
			}
		}
	}

	ImGui::SeparatorText(T(TKEY("fg_header"), "Frame Generation"));
	{
		std::vector<const char*>    fgLabels = { T(TKEY("fg_method_none"), "None") };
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
				settings.frameGenMethod = (uint)fgMethods[std::clamp(fgSel, 0, static_cast<int>(fgMethods.size()) - 1)];
		}

		if (settings.frameGeneration && GetFrameGenMethod() == FrameGenMethod::kDLSSG && dlssgAvailable) {
			const uint32_t maxFrames = streamline->GetDLSSGMaxFramesToGenerate();
			const uint     maxMultiplier = std::clamp<uint>(maxFrames > 0u ? maxFrames + 1u : 2u, 2u, 6u);
			std::vector<std::string> multStrings = {
				streamline->IsDLSSGDynamicSupported()
					? std::string(T(TKEY("fg_dynamic"), "Dynamic"))
					: std::string(T(TKEY("fg_auto"), "Auto")) };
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
		const std::vector<const char*> reflexStates = { "Off", "On", T(TKEY("reflex_on_boost"), "On + Boost") };
		const bool fgForcesReflex = IsFrameGenerationActive() &&
		                            (GetFrameGenMethod() == FrameGenMethod::kDLSSG || GetFrameGenMethod() == FrameGenMethod::kFSR);
		if (fgForcesReflex) {
			int idx = GetEffectiveReflex() ? (settings.reflexBoost ? 2 : 1) : 0;
			DrawStepper(T(TKEY("nv_reflex"), "NVIDIA Reflex Low Latency"), &idx, reflexStates, /*disabled=*/true);
			ImGui::SameLine();
			ImGui::TextDisabled("%s", GetFrameGenMethod() == FrameGenMethod::kDLSSG ?
			                              T(TKEY("reflex_forced_dlssg"), "(forced on by DLSS-G)") :
			                              T(TKEY("reflex_forced_fsrfg"), "(forced off by FSR frame gen)"));
		} else {
			int idx = settings.reflexEnabled ? (settings.reflexBoost ? 2 : 1) : 0;
			if (DrawStepper(T(TKEY("nv_reflex"), "NVIDIA Reflex Low Latency"), &idx, reflexStates)) {
				settings.reflexEnabled = (idx >= 1);
				settings.reflexBoost = (idx == 2);
			}
		}
	}
}

void Upscaling::SaveSettings(json& o_json)
{
	o_json = settings;
	auto iniSettingCollection = CS_ENGINE_READ(Ini, Other, globals::game::iniPrefSettingCollection);
	if (iniSettingCollection) {
		auto setting = iniSettingCollection->GetSetting("bUseTAA:Display");
		if (setting) {
			iniSettingCollection->WriteSetting(setting);
		}
	}
}

void Upscaling::LoadSettings(json& o_json)
{
	settings = o_json;

	constexpr auto enumCount = 5;
	if (settings.upscaleMethod >= static_cast<uint>(enumCount)) {
		logger::warn("[Upscaling] Loaded upscaleMethod {} out of range, clamping to {}", settings.upscaleMethod.Get(), enumCount - 1);
		settings.upscaleMethod = enumCount - 1;
	}
	if (settings.upscaleMethodNoDLSS >= static_cast<uint>(enumCount) ||
		settings.upscaleMethodNoDLSS == static_cast<uint>(UpscaleMethod::kDLSS))
		settings.upscaleMethodNoDLSS = static_cast<uint>(UpscaleMethod::kFSR);

	constexpr auto fgMethodCount = 2;
	if (settings.frameGenMethod >= static_cast<uint>(fgMethodCount))
		settings.frameGenMethod = static_cast<uint>(FrameGenMethod::kDLSSG);

	if (settings.reflexLowLatencyMode && !settings.reflexEnabled) {
		settings.reflexEnabled = true;
		settings.reflexBoost = settings.reflexLowLatencyBoost;
		settings.reflexLowLatencyMode = false;
		settings.reflexLowLatencyBoost = false;
	}
	if (settings.qualityMode > 4) {
		logger::warn("[Upscaling] Loaded qualityMode {} out of range, clamping to 4 (Ultra Performance)", settings.qualityMode.Get());
		settings.qualityMode = 4;
	}
	auto iniSettingCollection = CS_ENGINE_READ(Ini, Other, globals::game::iniPrefSettingCollection);
	if (iniSettingCollection) {
		auto setting = iniSettingCollection->GetSetting("bUseTAA:Display");
		if (setting) {
			iniSettingCollection->ReadSetting(setting);
		}
	}
}

void Upscaling::RestoreDefaultSettings()
{
	settings = {};
}

void Upscaling::DataLoaded()
{
	Util::DisableVanillaTAA();

	static auto fDRClampOffset = CS_ENGINE_READ(Ini, Other, RE::GetINISetting("fDRClampOffset:Display"));
	fDRClampOffset->data.f = 0.0f;

	// unk88 keeps the dynamic-resolution viewport, which rounds the 16x1 lens flare visibility target to nothing
	const auto& effects = CS_ENGINE_READ(ImageSpace, Other, RE::ImageSpaceManager::GetSingleton())->effects;
	const auto visibilityIndex = RE::ImageSpaceManager::GetCurrentIndex(RE::ImageSpaceManager::ISLensFlareVisibility);
	if (visibilityIndex < effects.size() && effects[visibilityIndex])
		effects[visibilityIndex]->unk88 = false;
}

void Upscaling::Load()
{
	// Frame-generation proxies require synchronous present from the first frame.
	if (DxvkLoader::IsLoaded())
		FrameGen::DxvkPresenter::Get().PresetSyncPresent(settings.frameGeneration);

	if (DxvkLoader::IsLoaded()) {
		// The present mode, set before DXVK creates the swapchain. Tear-free (MAILBOX) while the frame rate is capped, tearing while
		// it is not.
		//
		// Capped, the cap paces the output anyway, and DLSS-G's flip metering cannot space its generated frame across tearing
		// presents: with IMMEDIATE the real and the generated frame can land back to back.
		//
		// Uncapped, MAILBOX would block in present at vblank and pin DLSS-G's output to the refresh rate, and the rendered rate to
		// the refresh rate over the multiplier. A user who asked for an unlimited frame rate does not want that.
		//
		// To judge DLSS-G's pacing, look at display changes, not present calls: sl.dlss_g emits its generated frame inside the same
		// present as the real one, so half its present calls come within a millisecond of each other, and the flips are spaced later.
		//
		// Switching costs a swapchain recreate (MAILBOX is outside IMMEDIATE's compatible-mode group on NVIDIA), so it is done only
		// when the setting changes.
		FrameGen::DxvkPresenter::Get().PresetTearing(GetPresentModePreference() != 0);
	}

	if (DxvkLoader::IsLoaded()) {
		// Always preload, before DXVK creates VkInstance so its Vulkan loader aliases the interposer.
		// This deliberately does not consult saved settings. Interposition can only be established
		// here, so gating it on whichever upscaler/frame-generation values happened to be saved is
		// what forced a restart to turn either on. With the interposer always installed, every
		// upscaler and frame generation can be switched in-game. Nothing is spent until a feature is
		// actually evaluated -- DXVK still runs on the real driver in the meantime.
		Streamline::GetSingleton()->PreloadInterposer();
	}

	const auto iatOriginal = SKSE::PatchIAT(hk_D3D11CreateDeviceAndSwapChainUpscaling, "d3d11.dll", "D3D11CreateDeviceAndSwapChain");
	*(uintptr_t*)&ptrD3D11CreateDeviceAndSwapChainUpscaling = DxvkLoader::IsLoaded() ?
	                                                              reinterpret_cast<uintptr_t>(DxvkLoader::GetD3D11CreateDeviceAndSwapChain()) :
	                                                              iatOriginal;
	// The IAT patch alone does not survive RenderDoc; see RedirectImportCallSites.
	Util::RedirectImportCallSites(::GetModuleHandleW(nullptr), "d3d11.dll", "D3D11CreateDeviceAndSwapChain",
		reinterpret_cast<void*>(&hk_D3D11CreateDeviceAndSwapChainUpscaling));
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

struct FaceGen_CopyRenderTarget
{
	static RE::NiTexture::RendererData* thunk(RE::BSGraphics::Renderer* a_renderer, RE::RENDER_TARGET a_target, D3D11_USAGE a_usage)
	{
		auto source = REX::W32::AsReal(a_renderer->GetRuntimeData().renderTargets[a_target].texture);
		if (!source) {
			logger::error("[Upscaling] FaceGen texture copy skipped: missing source render target");
			return nullptr;
		}

		// The render target manager is stored inline at this relocation.
		static REL::Relocation<RE::BSGraphics::RenderTargetManager*> renderTargetManager{ REL::RelocationID(524970, 411451) };
#if defined(SKYRIM_CROSS_VR) || defined(ENABLE_SKYRIM_AE)
		const auto& properties = renderTargetManager->GetRenderTargetProperties(a_target);
#else
		const auto& properties = renderTargetManager->GetRenderTargetProperties(a_target);
#endif
		using CreateTexture = RE::NiTexture::RendererData*(RE::BSGraphics::Renderer*, uint32_t, uint32_t, const void*, D3D11_USAGE, DXGI_FORMAT, bool);
		static REL::Relocation<CreateTexture> createTexture{ REL::RelocationID(75511, 77303) };
		auto texture = createTexture(a_renderer, properties.width, properties.height, nullptr, a_usage, DXGI_FORMAT_R8G8B8A8_UNORM, false);
		if (!texture) {
			logger::error("[Upscaling] FaceGen texture allocation failed ({}x{}, usage {})", properties.width, properties.height, static_cast<uint32_t>(a_usage));
			return nullptr;
		}

		if (!texture->texture || (a_usage != D3D11_USAGE_STAGING && !texture->resourceView)) {
			logger::error("[Upscaling] FaceGen texture allocation returned incomplete resources ({}x{})", properties.width, properties.height);
			if (texture->resourceView)
				texture->resourceView->Release();
			if (texture->texture)
				texture->texture->Release();
			delete texture;
			return nullptr;
		}

		// The raw context takes D3D11 objects: the new texture may be an engine texture's tripwire handle (CS_ORG_ENGINE_TEXTURES).
		globals::d3d::context->CopyResource(RenderGraph::Engine::Tripwire::Unwrap(texture->texture), RenderGraph::Engine::Tripwire::Unwrap(source));
		return texture;
	}
	static inline REL::Relocation<decltype(thunk)> func;
};

void Upscaling::PostPostLoad()
{
	// The frame anchors run it after every late epoch: the upscaler, frame generation or the present may follow one directly.
	FrameAnchors::SetLateEpochHook([] { globals::features::upscaling.SeparateFromGraphEpochs(); });

	stl::detour_thunk<MenuManagerDrawInterfaceStartHook>(REL::RelocationID(79947, 82084));

	// Calculates render resolution and temporal jitter.
	stl::write_thunk_call<Main_UpdateJitter>(Util::VersionedRelocation::RendererBeginJitterCall());

	// Performs upscaling between volumetric lighting and post-processing.
	if (!RenderGraph::Engine::GraphMode())
		stl::write_thunk_call<Main_PostProcessing>(REL::RelocationID(100430, 107148).address() + REL::Relocate(0x1F0, 0x1E7));

	// Patches facegen texture generation to not use dynamic resolution
	const auto faceGenUpdate = REL::RelocationID(26455, 27041).address();
	const auto faceGenCopy = faceGenUpdate + Util::VersionedRelocation::Select(0x119, 0x187, 0x19E);
	if (Util::VersionedRelocation::IsCallTo(faceGenCopy, REL::RelocationID(75524, 77318).address())) {
		stl::write_thunk_call<FaceGen_CopyRenderTarget>(faceGenCopy);
	} else {
		logger::warn("[Upscaling] FaceGen texture allocation guard not installed: unexpected copy call");
	}
	stl::detour_thunk<BSFaceGenManager_UpdatePendingCustomizationTextures>(faceGenUpdate);

	// Prevents dynamic resolution from affecting the precipitation camera.
	stl::write_thunk_call<Main_RenderPrecipitation>(REL::RelocationID(35560, 36559).address() + Util::VersionedRelocation::Select(0x3A1, 0x3A1, 0x3BF));

	// Forces FXAA off.
	stl::detour_thunk<BSImageSpace_Init_FXAA>(REL::RelocationID(98974, 105626));

	logger::info("[Upscaling] Installed hooks");
}

#undef I18N_KEY_PREFIX

Upscaling::UpscaleMethod Upscaling::GetUpscaleMethod() const
{
	auto* streamline = Streamline::GetSingleton();
	auto method = static_cast<UpscaleMethod>(settings.upscaleMethod.Get());
	for (uint32_t fallback = 0; fallback < 3; ++fallback) {
		if (method == UpscaleMethod::kDLSS && !streamline->IsDLSSSupported()) {
			method = static_cast<UpscaleMethod>(settings.upscaleMethodNoDLSS.Get());
			if (method == UpscaleMethod::kDLSS)
				method = UpscaleMethod::kFSR;
			continue;
		}
		if (method == UpscaleMethod::kXeSS && !streamline->IsXeSSSupported()) {
			method = UpscaleMethod::kFSR;
			continue;
		}
		if (method == UpscaleMethod::kFSR && !streamline->IsFSRSupported())
			return UpscaleMethod::kTAA;
		return method;
	}
	return UpscaleMethod::kTAA;
}

void Upscaling::ApplyHardwareDefaults()
{
	static bool applied = false;
	if (applied)
		return;
	applied = true;

	if (settings.hardwareDefaultsApplied)
		return;
	settings.hardwareDefaultsApplied = true;

	auto* sl = Streamline::GetSingleton();

	if (settings.upscaleMethod == (uint)UpscaleMethod::kFSR) {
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

	// The hardware defaults leave Reflex's low-latency mode off. Streamline::Initialize still loads the feature, for frame generation.
}

Upscaling::FrameGenMethod Upscaling::GetFrameGenMethod() const
{
	auto* sl = Streamline::GetSingleton();
	const auto selected = static_cast<FrameGenMethod>(settings.frameGenMethod.Get());
	if (selected == FrameGenMethod::kDLSSG)
		return sl->IsDLSSGSupported() ? FrameGenMethod::kDLSSG : FrameGenMethod::kFSR;
	return sl->IsFSRFGSupported() ? FrameGenMethod::kFSR :
	       sl->IsDLSSGSupported() ? FrameGenMethod::kDLSSG :
	                                FrameGenMethod::kFSR;
}

Upscaling::UpscaleMethod Upscaling::FrameUpscaleMethod() const
{
	if (!FollowsRevisions())
		return GetUpscaleMethod();
	static_assert(static_cast<std::uint32_t>(UpscaleMethod::kXeSS) == static_cast<std::uint32_t>(RenderGraph::Frame::Vars::Upscaler::XeSS));
	// None before the first adoption, so the first frames upscale nothing rather than evaluate into a texture not yet made.
	return static_cast<UpscaleMethod>(RenderGraph::Frame::Vars::Adopted(RenderGraph::Frame::Vars::UpscaleMethod()));
}

uint Upscaling::FrameQualityMode() const
{
	if (!FollowsRevisions())
		return settings.qualityMode.Get();
	// The quality the adopted render size was derived from (Vars::RenderSize).
	return RenderGraph::Frame::Vars::Adopted(RenderGraph::Frame::Vars::UpscalerOptionsVar()).qualityMode;
}

bool Upscaling::IsFrameGenerationActive() const
{
	return IsFrameGenerationSelected() && FrameGen::ActivePresenter().Surface().ready;
}

bool Upscaling::IsFrameGenerationSelected() const
{
	if (!loaded || !settings.frameGeneration)
		return false;
	if (!FrameGen::ActivePresenter().Available())
		return false;
	auto fgMethod = GetFrameGenMethod();
	if (fgMethod == FrameGenMethod::kDLSSG)
		return Streamline::GetSingleton()->IsDLSSGSupported();
	return Streamline::GetSingleton()->IsFSRFGSupported();
}

void Upscaling::BeginRenderFrame()
{
	ApplyTestRequests();
	LogFrameGenTestStats();
	auto* dxvk = DXVKInterop::GetSingleton();
	// A quarantined ring is recreated here. A failed recovery (a lost device above all) is reported once, not every frame.
	// frameGeneration stays as it is: it is persisted user configuration, and IsFrameGenerationActive() is false while the ring
	// is faulted.
	static bool ringRecoveryReported = false;
	if (dxvk->HasCommandRingFault()) {
		if (!dxvk->RecoverCommandRing()) {
			if (!std::exchange(ringRecoveryReported, true))
				logger::error("[Upscaling] Vulkan command-ring recovery failed; falling back to TAA");
		} else {
			ringRecoveryReported = false;
		}
	}

	auto& hdr = globals::features::hdrDisplay;
	if (hdr.loaded)
		hdr.BeginRenderFrame();
	else
		FrameGen::ActivePresenter().BeginFrame();

	// The presenter's committed format, for the hudless texture. Written every frame, so only a change is an event. Unknown means
	// no format is committed yet (at startup, and during a colour space change), so the last one stays.
	if (const auto surface = FrameGen::ActivePresenter().Surface(); surface.format != rhi::Format::Unknown) {
		DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
		if (surface.format == rhi::Format::R8G8B8A8_UNorm)
			format = DXGI_FORMAT_R8G8B8A8_UNORM;
		else if (surface.format == rhi::Format::B8G8R8A8_UNorm)
			format = DXGI_FORMAT_B8G8R8A8_UNORM;
		else if (surface.format == rhi::Format::R10G10B10A2_UNorm)
			format = DXGI_FORMAT_R10G10B10A2_UNORM;
		RenderGraph::Frame::Vars::Set(RenderGraph::Frame::Vars::PresenterFormat(), { static_cast<std::uint32_t>(format), surface.hdr10 }, "Upscaling::BeginRenderFrame");
	}
}

void Upscaling::CreateUpscaledTexture()
{
	// The graph declares its own, which follows the display size and the method.
	if (UpscaledResource())
		return;

	auto renderer = CS_ENGINE_READ(Renderer, Other, globals::game::renderer);
	auto& main = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN];

	D3D11_TEXTURE2D_DESC texDesc{};
	REX::W32::AsReal(main.texture)->GetDesc(&texDesc);

	texDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

	// Kept once made: a method change destroys nothing, so nothing in flight can still use a released texture.
	upscaledTexture = new Texture2D(texDesc);
	Util::SetResourceName(upscaledTexture->resource.get(), "Upscaling::UpscaledTexture");

	D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
	srvDesc.Format = texDesc.Format;
	srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
	srvDesc.Texture2D.MostDetailedMip = 0;
	srvDesc.Texture2D.MipLevels = 1;
	upscaledTexture->CreateSRV(srvDesc);

	D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = {};
	uavDesc.Format = texDesc.Format;
	uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
	uavDesc.Texture2D.MipSlice = 0;
	upscaledTexture->CreateUAV(uavDesc);

	logger::info("[Upscaling] Created upscaled texture ({}x{}, format={})",
		texDesc.Width, texDesc.Height, static_cast<int>(texDesc.Format));
}

ID3D11Texture2D* Upscaling::UpscaledResource() const
{
	return ORGUpscaling::Get().Texture(ORGUpscaling::Target::Upscaled, upscaledTexture ? upscaledTexture->resource.get() : nullptr);
}

ID3D11PixelShader* Upscaling::GetDepthRefractionUpscalePS()
{
	if (!depthRefractionUpscalePS) {
		logger::debug("Compiling DepthRefractionUpscalePS.hlsl");
		depthRefractionUpscalePS.attach((ID3D11PixelShader*)Util::CompileShader(L"Data/Shaders/Upscaling/DepthRefractionUpscalePS.hlsl", {}, "ps_5_0"));
	}
	return depthRefractionUpscalePS.get();
}

ID3D11PixelShader* Upscaling::GetUnderwaterMaskUpscalePS()
{
	if (!underwaterMaskUpscalePS) {
		logger::debug("Compiling UnderwaterMaskUpscalePS.hlsl");
		underwaterMaskUpscalePS.attach((ID3D11PixelShader*)Util::CompileShader(L"Data/Shaders/Upscaling/UnderwaterMaskUpscalePS.hlsl", {}, "ps_5_0"));
	}
	return underwaterMaskUpscalePS.get();
}

ID3D11VertexShader* Upscaling::GetUpscaleVS()
{
	if (!upscaleVS) {
		logger::debug("Compiling UpscaleVS.hlsl");
		upscaleVS.attach((ID3D11VertexShader*)Util::CompileShader(L"Data/Shaders/Upscaling/UpscaleVS.hlsl", {}, "vs_5_0"));
	}
	return upscaleVS.get();
}

ID3D11PixelShader* Upscaling::GetCopyHudlessPS()
{
	if (!copyHudlessPS) {
		logger::debug("Compiling CopyHudlessPS.hlsl");
		copyHudlessPS.attach((ID3D11PixelShader*)Util::CompileShader(L"Data/Shaders/Upscaling/CopyHudlessPS.hlsl", {}, "ps_5_0"));
	}
	return copyHudlessPS.get();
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

void Upscaling::ConfigureTAA()
{
	auto upscaleMethod = FrameUpscaleMethod();

	// Force temporal AA on for every method except the explicit no-AA mode.
	Util::SetTemporal(upscaleMethod != UpscaleMethod::kNONE);
}

float2 Upscaling::FrameResolutionRatio()
{
	const auto& upscaling = globals::features::upscaling;
	return upscaling.loaded ? float2{ upscaling.dynamicResolutionWidthRatio, upscaling.dynamicResolutionHeightRatio } : float2{ 1.0f, 1.0f };
}

namespace
{
	// AE 1.7.104's second jitter pair as ConfigureUpscaling found it, which PostDisplay puts back.
	std::array<float, 2> g_jitterCopy{};
}

void Upscaling::ConfigureUpscaling(RE::BSGraphics::State* a_viewport, std::array<float, 2>& a_jitter)
{
	// The frame's method and quality: the adopted revision's, so the render size, the textures and the builds switch together.
	const auto upscaleMethod = FrameUpscaleMethod();
	const uint qualityMode = FrameQualityMode();

	// Plain D3D11 makes its upscaled texture on first need. The graph's follows its declaration.
	if (upscaleMethod == UpscaleMethod::kFSR || upscaleMethod == UpscaleMethod::kDLSS || upscaleMethod == UpscaleMethod::kXeSS)
		CreateUpscaledTexture();
	FrameGen::Controller::GetSingleton()->Reconcile();

	projectionPosScaleX = a_viewport->projectionPosScaleX;
	projectionPosScaleY = a_viewport->projectionPosScaleY;
	if (const auto* copy = RenderGraph::Frame::PostChain::JitterCopy(a_viewport))
		g_jitterCopy = { copy[0], copy[1] };

	auto state = globals::state;
	// The full display size: the adopted DisplaySize frame variable.
	const float2 screenSize = Util::DisplaySize();

	auto screenWidth = static_cast<int>(screenSize.x);
	auto screenHeight = static_cast<int>(screenSize.y);
	RenderGraph::Frame::Vars::Extent2D renderSize{ static_cast<std::uint32_t>(screenWidth), static_cast<std::uint32_t>(screenHeight) };

	// Plain D3D11 adopts no DisplaySize before its first frames: with no display size there is no render size or jitter to derive,
	// so such a frame takes the unscaled branch.
	const bool displayKnown = screenWidth > 0 && screenHeight > 0;
	if (displayKnown && (upscaleMethod == UpscaleMethod::kFSR || upscaleMethod == UpscaleMethod::kXeSS || upscaleMethod == UpscaleMethod::kDLSS)) {
		namespace Vars = RenderGraph::Frame::Vars;
		// With the render graph the adopted render size, which sized the textures this frame binds. Its method and quality are
		// the ones FrameUpscaleMethod and FrameQualityMode return. Plain D3D11 derives it the same way from the settings.
		const auto derived = FollowsRevisions() ? Vars::Adopted(Vars::RenderSize()) :
		                                          Vars::RenderSizeFor({ static_cast<std::uint32_t>(screenWidth), static_cast<std::uint32_t>(screenHeight) },
														  { static_cast<Vars::Upscaler>(upscaleMethod), qualityMode });
		auto renderWidth = static_cast<int>((std::max)(derived.width, 1u));
		auto renderHeight = static_cast<int>((std::max)(derived.height, 1u));

		// Report the internal resolution whenever the quality preset actually changes it, so a
		// preset that silently fails to apply is visible without guessing from frame rate.
		{
			static int s_lastW = 0, s_lastH = 0;
			static uint s_lastQuality = UINT_MAX;
			if (s_lastW != renderWidth || s_lastH != renderHeight || s_lastQuality != qualityMode) {
				s_lastW = renderWidth; s_lastH = renderHeight; s_lastQuality = qualityMode;
				logger::info("[Upscaling] internal resolution {}x{} from {}x{} (quality {}, ratio {:.2f}x, method {})",
					renderWidth, renderHeight, screenWidth, screenHeight, qualityMode,
					Vars::UpscaleRatio(qualityMode), static_cast<uint>(upscaleMethod));
			}
		}
		resolutionScale.x = static_cast<float>(renderWidth) / static_cast<float>(screenWidth);
		resolutionScale.y = static_cast<float>(renderHeight) / static_cast<float>(screenHeight);
		renderSize = { static_cast<std::uint32_t>(renderWidth), static_cast<std::uint32_t>(renderHeight) };

		auto phaseCount = GetJitterPhaseCount(renderWidth, screenWidth);

		GetJitterOffset(&jitter.x, &jitter.y, state->frameCount, phaseCount);

		a_jitter[0] = -2.0f * jitter.x / renderWidth;
		a_jitter[1] = 2.0f * jitter.y / renderHeight;
	} else {
		resolutionScale = float2{ 1.0f, 1.0f };

		jitter.x = -a_jitter[0] * screenWidth / 2.0f;

		jitter.y = a_jitter[1] * screenHeight / 2.0f;
	}
	// Native keeps its jitter render-side (the frame camera): game-side picking and culling see an unjittered projection.
	if (!Snapshot::FrameCamera::Owned()) {
		a_viewport->projectionPosScaleX = a_jitter[0];
		a_viewport->projectionPosScaleY = a_jitter[1];
		if (auto* copy = RenderGraph::Frame::PostChain::JitterCopy(a_viewport)) {
			copy[0] = a_jitter[0];
			copy[1] = a_jitter[1];
		}
	}

	// Guest and D3D11 draw the world into the top-left render-size part of display-sized engine targets, and the engine's viewports
	// take that part from its dynamic resolution ratios. Native's world targets are render-sized, so it leaves them alone.
	if (!RenderGraph::Engine::Native::Active()) {
		auto& runtimeData = a_viewport->GetRuntimeData();
		runtimeData.dynamicResolutionPreviousWidthRatio = dynamicResolutionWidthRatio;
		runtimeData.dynamicResolutionPreviousHeightRatio = dynamicResolutionHeightRatio;
		runtimeData.dynamicResolutionWidthRatio = resolutionScale.x;
		runtimeData.dynamicResolutionHeightRatio = resolutionScale.y;
		runtimeData.dynamicResolutionLock = 1;
	}

	dynamicResolutionWidthRatio = resolutionScale.x;
	dynamicResolutionHeightRatio = resolutionScale.y;

	// Written every frame. Only a changed value is an event. The options are the ones the settings choose now, which the next
	// revision carries; that revision derives its method, render size and ratios from them (Vars::RenderSize).
	{
		namespace Vars = RenderGraph::Frame::Vars;
		constexpr std::string_view writer = "Upscaling::ConfigureUpscaling";
		const auto method = static_cast<Vars::Upscaler>(GetUpscaleMethod());
		const bool hdr = globals::features::hdrDisplay.loaded && globals::features::hdrDisplay.IsHDREnabledForFrame();
		Vars::Set(Vars::UpscalerOptionsVar(), { method, settings.qualityMode.Get(), { static_cast<std::uint32_t>(screenWidth), static_cast<std::uint32_t>(screenHeight) }, hdr }, writer);
	}

	static float s_loggedScale = -1.0f;
	static int s_loggedMethod = -1;
	if (std::abs(resolutionScale.x - s_loggedScale) > 0.001f || (int)upscaleMethod != s_loggedMethod) {
		s_loggedScale = resolutionScale.x;
		s_loggedMethod = (int)upscaleMethod;
		logger::debug("[Upscaling] active method={} scale={:.3f} render={}x{} display={}x{}",
			(int)upscaleMethod, resolutionScale.x,
			(int)(screenSize.x * resolutionScale.x), (int)(screenSize.y * resolutionScale.y),
			(int)screenSize.x, (int)screenSize.y);
	}
}

void Upscaling::SetupResources()
{
	auto renderer = CS_ENGINE_READ(Renderer, Other, globals::game::renderer);
	auto& main = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN];

	D3D11_TEXTURE2D_DESC texDesc{};
	D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
	D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = {};

	REX::W32::AsReal(main.texture)->GetDesc(&texDesc);
	REX::W32::AsReal(main.SRV)->GetDesc(&srvDesc);
	REX::W32::AsReal(main.UAV)->GetDesc(&uavDesc);

	texDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

	texDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	srvDesc.Format = texDesc.Format;
	uavDesc.Format = texDesc.Format;

	D3D11_DEPTH_STENCIL_DESC depthStencilDesc = {};
	depthStencilDesc.DepthEnable = true;
	depthStencilDesc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
	depthStencilDesc.DepthFunc = D3D11_COMPARISON_ALWAYS;
	depthStencilDesc.StencilEnable = false;

	DX::ThrowIfFailed(globals::d3d::device->CreateDepthStencilState(&depthStencilDesc, upscaleDepthStencilState.put()));
	Util::SetResourceName(upscaleDepthStencilState.get(), "Upscaling::DepthUpscaleDepthStencilState");

	jitterCB = new ConstantBuffer(ConstantBufferDesc<JitterCB>(), "Upscaling::JitterCB");

	D3D11_BLEND_DESC blendDesc = {};
	blendDesc.AlphaToCoverageEnable = false;
	blendDesc.IndependentBlendEnable = false;
	blendDesc.RenderTarget[0].BlendEnable = false;
	blendDesc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
	DX::ThrowIfFailed(globals::d3d::device->CreateBlendState(&blendDesc, upscaleBlendState.put()));
	Util::SetResourceName(upscaleBlendState.get(), "Upscaling::DepthUpscaleBlendState");

	D3D11_RASTERIZER_DESC rasterizerDesc = {};
	rasterizerDesc.FillMode = D3D11_FILL_SOLID;
	rasterizerDesc.CullMode = D3D11_CULL_NONE;
	rasterizerDesc.FrontCounterClockwise = false;
	rasterizerDesc.DepthBias = 0;
	rasterizerDesc.DepthBiasClamp = 0.0f;
	rasterizerDesc.SlopeScaledDepthBias = 0.0f;
	rasterizerDesc.DepthClipEnable = false;
	rasterizerDesc.ScissorEnable = false;
	rasterizerDesc.MultisampleEnable = false;
	rasterizerDesc.AntialiasedLineEnable = false;
	DX::ThrowIfFailed(globals::d3d::device->CreateRasterizerState(&rasterizerDesc, upscaleRasterizerState.put()));
	Util::SetResourceName(upscaleRasterizerState.get(), "Upscaling::DepthUpscaleRasterizerState");

	// Graph modes declare their textures and clients here. Plain D3D11 makes its textures on first need.
	ORGUpscaling::Get().Setup();

	auto* dxvk = DXVKInterop::GetSingleton();
	if (dxvk->Initialize()) {
		VkImage probeImage = VK_NULL_HANDLE;
		VkImageCreateInfo probeInfo{ VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
		if (dxvk->GetVkImage(REX::W32::AsReal(main.texture), &probeImage, nullptr, &probeInfo) && probeImage != VK_NULL_HANDLE) {
			logger::info("[Upscaling] DXVK texture->VkImage probe OK: main RT VkImage={:#x} ({}x{}, vkFormat={})",
				reinterpret_cast<uintptr_t>(probeImage), probeInfo.extent.width, probeInfo.extent.height, static_cast<int>(probeInfo.format));
		} else {
			logger::warn("[Upscaling] DXVK texture->VkImage probe FAILED");
		}

		dxvk->CreateCommandResources(3);

		auto* streamline = Streamline::GetSingleton();
		if (streamline->Initialize()) {
			streamline->SetVulkanDevice();
			FrameGen::ActivePresenter().SetTornDown(&Streamline::CompleteSwapchainTeardown);
		}

		ApplyHardwareDefaults();
	} else if (RenderGraph::Engine::Native::Active()) {
		// Native mode: Streamline came up with the native device (NativeDevice's NativeStreamline); its support is the device's adapter's.
		DxvkOrgInteropDeviceInfo vulkan{};
		const bool onVulkan = RenderGraph::Engine::Native::DescribeVulkanDevice(vulkan);
		Streamline::GetSingleton()->SetNativeDevice(onVulkan ? static_cast<void*>(vulkan.instance) : nullptr,
			onVulkan ? reinterpret_cast<void*>(vulkan.getInstanceProcAddr) : nullptr, onVulkan ? static_cast<void*>(vulkan.physicalDevice) : nullptr,
			RenderGraph::Engine::Native::AdapterLuid());
		// Frame generation's plugins load and unload between a replacement's destroy and create.
		FrameGen::ActivePresenter().SetTornDown(&Streamline::CompleteSwapchainTeardown);
		ApplyHardwareDefaults();
	} else if (RenderGraph::Mode::Current() == RenderGraph::Mode::Kind::SystemD3D11) {
		// System D3D11: DLSS on Streamline's D3D11 backend and FSR on FidelityFX's, both on the immediate context. No frame generation.
		Streamline::GetSingleton()->InitializeForD3D11(globals::d3d::device);
		ApplyHardwareDefaults();
	}
}

void Upscaling::ClearShaderCache()
{
	depthRefractionUpscalePS = nullptr;
	underwaterMaskUpscalePS = nullptr;
	upscaleVS = nullptr;
	copyHudlessPS = nullptr;
}

void UpdateCameraData()
{
	using func_t = decltype(&UpdateCameraData);
	static REL::Relocation<func_t> func{ RELOCATION_ID(75472, 77258) };
	func();
}

void Upscaling::PostDisplay()
{
	// Writes engine state: undoes the jitter and dynamic resolution ConfigureUpscaling wrote.
	auto viewport = CS_ENGINE_READ(GraphicsState, Other, globals::game::graphicsState);

	viewport->projectionPosScaleX = projectionPosScaleX;
	viewport->projectionPosScaleY = projectionPosScaleY;
	if (auto* copy = RenderGraph::Frame::PostChain::JitterCopy(viewport)) {
		copy[0] = g_jitterCopy[0];
		copy[1] = g_jitterCopy[1];
	}

	if (!RenderGraph::Engine::Native::Active()) {
		auto& runtimeData = viewport->GetRuntimeData();
		runtimeData.dynamicResolutionPreviousWidthRatio = 1;
		runtimeData.dynamicResolutionPreviousHeightRatio = 1;
		runtimeData.dynamicResolutionWidthRatio = 1;
		runtimeData.dynamicResolutionHeightRatio = 1;
		runtimeData.dynamicResolutionLock = 1;
	}

	CS_ENGINE_READ(Renderer, Other, globals::game::renderer)->UpdateViewPort(0, 0, 1);
	UpdateCameraData();
	Snapshot::FrameCamera::OnFullResolution(true);
	globals::state->RefreshBufferDim();
}

bool Upscaling::IsUpscalingActive() const
{
	auto method = FrameUpscaleMethod();

	if (method != UpscaleMethod::kFSR && method != UpscaleMethod::kXeSS && method != UpscaleMethod::kDLSS) {
		return false;
	}

	return resolutionScale.x < .99f;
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
			logger::info("[Upscaling] frame {}: the schedule has no upscaler passes yet (it just resumed); the dynamic-resolution upsample draws the frame", frame);
		}
		s_lastFrame = frame;
	}
}

void Upscaling::SeparateFromGraphEpochs()
{
	// The upscalers run through Streamline on the descriptor heap path (a Streamline plugin asks for VK_EXT_descriptor_heap, which the
	// render graph has enabled on DXVK's device). Their command buffer must not run directly after a render-graph epoch's command buffer,
	// which binds the graph's descriptor heaps: on NVIDIA's driver the evaluate then computes from the wrong descriptors whenever the two
	// run back to back on the GPU, and writes black or garbage output (docs/development/render-graph.md, "Hazard: external Vulkan work
	// directly after a graph epoch"). DXVK work that binds image descriptors in between avoids it: a UAV clear of a small typed texture, which DXVK
	// runs as a compute shader. A plain flush, an empty submission or a buffer fill does not. The frame anchors also run it after each
	// late epoch, so frame generation's present work never follows one either.
	// Native mode has no DXVK command stream to separate: its evaluates are graph work in the epoch's own list.
	if (!RenderGraphRuntime::Get().IsActive() || RenderGraph::Engine::Native::Active())
		return;
	if (!epochSeparator) {
		D3D11_TEXTURE2D_DESC desc{ 64, 64, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE, 0, 0 };
		winrt::com_ptr<ID3D11Texture2D> texture;
		if (FAILED(globals::d3d::device->CreateTexture2D(&desc, nullptr, texture.put())) ||
			FAILED(globals::d3d::device->CreateUnorderedAccessView(texture.get(), nullptr, epochSeparator.put()))) {
			logger::error("[Upscaling] The graph epoch separator could not be created; the upscaler may follow an epoch directly");
			return;
		}
		Util::SetResourceName(texture.get(), "Upscaling::EpochSeparator");
	}
	const UINT values[4] = { 1, 2, 3, 4 };
	globals::d3d::context->ClearUnorderedAccessViewUint(epochSeparator.get(), values);
}

void Upscaling::Upscale()
{
	ZoneScoped;

	if (IsWindowMinimized())
		return;

	auto state = globals::state;
	auto context = globals::d3d::context;
	auto renderer = CS_ENGINE_READ(Renderer, RecordTime, globals::game::renderer);
	const auto method = FrameUpscaleMethod();
	// The SDK options are this frame's: the adopted quality, the display size and the pre-exposure (Streamline sets them when
	// the evaluate records).
	const uint qualityMode = FrameQualityMode();

	context->OMSetRenderTargets(0, nullptr, nullptr);

	auto& motionVector = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMOTION_VECTOR];

	if (auto* dxvk = DXVKInterop::GetSingleton(); dxvk && dxvk->IsAvailable()) {
		// This is the thread issuing D3D11's commands: its ring submissions go through DXVK's command stream.
		dxvk->BindStreamThread();
		dxvk->PublishCommandTimings();
	}

	{
		// GPU time comes from the interop buffer's own timestamps (PublishCommandTimings above); a D3D11 timer
		// around the evaluation would straddle that buffer's submission and count the queue's idle time.
		state->BeginPerfEvent("Upscaling");
		CS_GPU_ZONE(globals::state->tracyCtx, "Upscaling Dispatch");

		// Engine target fields can be tripwire handles: Streamline and DXVK take the wrapped objects.
		using RenderGraph::Engine::Tripwire::Unwrap;
		auto* mainTexture = Unwrap(renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN].texture);
		auto* depthTexture = Unwrap(renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN].texture);
		auto* motionTexture = Unwrap(motionVector.texture);
		const auto displaySize = Util::DisplaySize();
		const auto renderSize = Util::ConvertToDynamic(displaySize);
		auto result = Streamline::EvaluationResult::kFailed;

		auto* upscaled = UpscaledResource();
		// The evaluate as the post stage's pass records inside the stage's block, after its earlier passes: there is nothing to separate,
		// and a D3D11 clear here would sit inside the stage's window.
		if (!ORGUpscaling::Get().EvaluatesInStage())
			SeparateFromGraphEpochs();
		if (upscaled) {
			switch (method) {
			case UpscaleMethod::kFSR:
				result = Streamline::GetSingleton()->EvaluateFSR(
					mainTexture, upscaled, depthTexture, motionTexture,
					(uint32_t)renderSize.x, (uint32_t)renderSize.y,
					(uint32_t)displaySize.x, (uint32_t)displaySize.y,
					qualityMode, settings.sharpnessFSR, jitter.x, jitter.y);
				break;
			case UpscaleMethod::kDLSS:
				result = Streamline::GetSingleton()->EvaluateDLSS(
					mainTexture, upscaled, depthTexture, motionTexture,
					(uint32_t)renderSize.x, (uint32_t)renderSize.y,
					(uint32_t)displaySize.x, (uint32_t)displaySize.y,
					qualityMode, jitter.x, jitter.y);
				break;
			case UpscaleMethod::kXeSS:
				result = Streamline::GetSingleton()->EvaluateXeSS(
					mainTexture, upscaled, depthTexture, motionTexture,
					(uint32_t)renderSize.x, (uint32_t)renderSize.y,
					(uint32_t)displaySize.x, (uint32_t)displaySize.y,
					qualityMode, settings.sharpnessFSR, jitter.x, jitter.y);
				break;
			default:
				result = Streamline::EvaluationResult::kSkipped;
				break;
			}
		}

		// Not timed: this is the first use of either image in DXVK's next command list, so DXVK moves the copy
		// into that list's init buffer, ahead of any timestamp a D3D11 timer here would write.
		// Graph mode: the copy is a pass at the Upscale anchor, which runs after this point (PerformUpscaling).
		if (result == Streamline::EvaluationResult::kReady)
			ORGUpscaling::Trace(ORGUpscaling::kTraceEvaluateReady);
		if (result == Streamline::EvaluationResult::kReady && !ORGUpscaling::Get().QueueCopyToMain())
			context->CopyResource(mainTexture, upscaled);
		else if (result == Streamline::EvaluationResult::kReady)
			ORGUpscaling::Trace(ORGUpscaling::kTraceCopyQueued);
		// Without an upscaled image the frame shows kMAIN at the render size, its ratios locked after the upscale. Logged, up to a bound.
		if (result != Streamline::EvaluationResult::kReady) {
			static std::atomic<std::uint32_t> s_logged{ 0 };
			if (s_logged.fetch_add(1, std::memory_order_relaxed) < 64)
				logger::warn("[Upscaling] render frame {}: the evaluate (method {}) was {}; kMAIN is not upscaled", Snapshot::Render().frame, static_cast<int>(method),
					result == Streamline::EvaluationResult::kSkipped ? "skipped" : "not made");
		}

		state->EndPerfEvent();
	}
}

void Upscaling::PerformUpscaling()
{
	ZoneScoped;
	CS_GPU_ZONE(globals::state->tracyCtx, "Upscaling");
	Upscale();
	UpscaleDepth();
	// Graph mode: the copy into kMAIN and the depth upscale queued above.
	ORGUpscaling::Get().RunUpscale();

	// Guest and D3D11: the engine draws at full size after the upscale.
	if (!RenderGraph::Engine::Native::Active())
		CS_ENGINE_READ(GraphicsState, Other, globals::game::graphicsState)->GetRuntimeData().dynamicResolutionLock = 1;

	UpdateCameraData();
	Snapshot::FrameCamera::OnFullResolution();
	globals::state->RefreshBufferDim();
}

Upscaling::JitterCB Upscaling::DepthUpscaleConstants()
{
	JitterCB jitterData;
	jitterData.jitter = jitter;
	constexpr float kEnterWideKernelRatio = 1.55f;
	constexpr float kExitWideKernelRatio = 1.45f;
	const float minScale = std::max(std::min(resolutionScale.x, resolutionScale.y), FLT_EPSILON);
	const float upscaleRatio = 1.0f / minScale;

	if (depthUpscaleUseWideKernel) {
		if (upscaleRatio < kExitWideKernelRatio) {
			depthUpscaleUseWideKernel = false;
		}
	} else {
		if (upscaleRatio > kEnterWideKernelRatio) {
			depthUpscaleUseWideKernel = true;
		}
	}

	jitterData.useWideKernel = depthUpscaleUseWideKernel ? 1.0f : 0.0f;
	jitterData.pad0 = 0.0f;
	return jitterData;
}

void Upscaling::UpscaleDepth()
{
	ZoneScoped;
	CS_GPU_ZONE(globals::state->tracyCtx, "Upscaling - Depth");

	if (!IsUpscalingActive()) {
		return;
	}

	auto state = globals::state;
	auto renderer = CS_ENGINE_READ(Renderer, RecordTime, globals::game::renderer);
	auto context = globals::d3d::context;
	auto deferred = globals::deferred;
	if (!state || !renderer || !context || !deferred || !deferred->linearSampler || !jitterCB || !upscaleRasterizerState || !upscaleBlendState || !upscaleDepthStencilState) {
		return;
	}

	const float2 screenSize = Util::DisplaySize();
	if (screenSize.x <= 0.0f || screenSize.y <= 0.0f) {
		return;
	}

	const JitterCB jitterData = DepthUpscaleConstants();
	// Graph mode: the copies and both draws are passes at the Upscale anchor, which PerformUpscaling runs next.
	if (ORGUpscaling::Get().QueueDepthUpscale(jitterData.jitter, jitterData.useWideKernel))
		return;

	auto& depth = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN];
	auto& depthCopy = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN_COPY];
	auto& refractionNormals = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGET::kREFRACTION_NORMALS];
	auto& saoCameraZ = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGET::kSAO_CAMERAZ];
	auto& underwaterMask = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGET::kUNDERWATER_MASK];

	if (!depth.texture || !depth.views[0] || !depthCopy.texture || !depthCopy.depthSRV ||
		!refractionNormals.texture || !refractionNormals.textureCopy || !refractionNormals.SRVCopy || !refractionNormals.RTV || !saoCameraZ.RTV ||
		!underwaterMask.texture || !underwaterMask.textureCopy || !underwaterMask.SRVCopy || !underwaterMask.RTV) {
		return;
	}
	auto* fullscreenVS = GetUpscaleVS();
	auto* depthUpscalePS = GetDepthRefractionUpscalePS();
	auto* underwaterMaskPS = GetUnderwaterMaskUpscalePS();
	if (!fullscreenVS || !depthUpscalePS || !underwaterMaskPS) {
		return;
	}

	state->BeginPerfEvent("Render Target Upscaling");

	context->IASetInputLayout(nullptr);
	context->IASetVertexBuffers(0, 0, nullptr, nullptr, nullptr);
	context->IASetIndexBuffer(nullptr, DXGI_FORMAT_UNKNOWN, 0);
	context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

	context->VSSetShader(fullscreenVS, nullptr, 0);

	D3D11_VIEWPORT viewport = {};
	viewport.TopLeftX = 0.0f;
	viewport.TopLeftY = 0.0f;
	viewport.Width = screenSize.x;
	viewport.Height = screenSize.y;
	viewport.MinDepth = 0.0f;
	viewport.MaxDepth = 1.0f;
	context->RSSetViewports(1, &viewport);

	context->RSSetState(upscaleRasterizerState.get());
	context->OMSetBlendState(upscaleBlendState.get(), nullptr, 0xffffffff);

	ID3D11SamplerState* samplers[] = { deferred->linearSampler };
	context->PSSetSamplers(0, ARRAYSIZE(samplers), samplers);

	jitterCB->Update(jitterData);
	auto bufferArray = jitterCB->CB();
	context->PSSetConstantBuffers(0, 1, &bufferArray);

	// Engine target fields can be tripwire handles: DXVK's context takes the wrapped objects.
	using RenderGraph::Engine::Tripwire::Unwrap;
	const auto copyIfNonAliased = [&](ID3D11Resource* dst, ID3D11Resource* src) {
		dst = Unwrap(dst);
		src = Unwrap(src);
		if (dst && src && dst != src) {
			context->CopyResource(dst, src);
		}
	};

	{
		CS_GPU_ZONE(globals::state->tracyCtx, "Upscaling - Depth Upscale");

		copyIfNonAliased(REX::W32::AsReal(depthCopy.texture), REX::W32::AsReal(depth.texture));

		context->OMSetDepthStencilState(upscaleDepthStencilState.get(), 0x00);

		copyIfNonAliased(REX::W32::AsReal(refractionNormals.textureCopy), REX::W32::AsReal(refractionNormals.texture));

		ID3D11ShaderResourceView* srvs[] = { Unwrap(refractionNormals.SRVCopy), Unwrap(depthCopy.depthSRV), Unwrap(depthCopy.stencilSRV) };
		context->PSSetShaderResources(0, ARRAYSIZE(srvs), srvs);

		ID3D11RenderTargetView* rtvs[] = { Unwrap(refractionNormals.RTV), Unwrap(saoCameraZ.RTV) };
		context->OMSetRenderTargets(2, rtvs, Unwrap(depth.views[0]));

		context->PSSetShader(depthUpscalePS, nullptr, 0);
		globals::profiler->BeginPass("Upscaling::DepthUpscale");
		context->Draw(3, 0);
		globals::profiler->EndPass();
	}

	{
		CS_GPU_ZONE(globals::state->tracyCtx, "Upscaling - Underwater Mask");

		viewport.Width = screenSize.x * 0.5f;
		viewport.Height = screenSize.y * 0.5f;
		context->RSSetViewports(1, &viewport);

		copyIfNonAliased(REX::W32::AsReal(underwaterMask.textureCopy), REX::W32::AsReal(underwaterMask.texture));

		context->OMSetDepthStencilState(nullptr, 0x00);

		ID3D11ShaderResourceView* srvs[] = { Unwrap(underwaterMask.SRVCopy), Unwrap(depthCopy.depthSRV) };
		context->PSSetShaderResources(0, ARRAYSIZE(srvs), srvs);

		ID3D11RenderTargetView* rtvs[] = { Unwrap(underwaterMask.RTV) };
		context->OMSetRenderTargets(ARRAYSIZE(rtvs), rtvs, nullptr);

		context->PSSetShader(underwaterMaskPS, nullptr, 0);
		globals::profiler->BeginPass("Upscaling::UnderwaterMaskUpscale");
		context->Draw(3, 0);
		globals::profiler->EndPass();
	}

	ID3D11ShaderResourceView* nullPSResources[3] = { nullptr, nullptr, nullptr };
	context->PSSetShaderResources(0, ARRAYSIZE(nullPSResources), nullPSResources);

	state->EndPerfEvent();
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
		if (s_lastSubmitFrame != renderFrame) {
			s_lastSubmitFrame = renderFrame;
			if (Streamline::RenderThreadSimulationMarkers() || (snapshot && s_lastSimEndSnapshot != snapshot->id)) {
				if (snapshot)
					s_lastSimEndSnapshot = snapshot->id;
				streamline->SetPCLMarker(Streamline::PclMarker::SimulationEnd);
			}
			streamline->SetPCLMarker(Streamline::PclMarker::RenderSubmitStart);
		}
	}
	upscaling.ConfigureTAA();
	std::array<float, 2> jitter{};
	if (RenderGraph::Frame::PostChain::OwnsJitter())
		jitter = RenderGraph::Frame::PostChain::UpdateJitter(a_state);
	else {
		func(a_state);
		jitter = { a_state->projectionPosScaleX, a_state->projectionPosScaleY };
	}
	// ConfigureUpscaling moves this frame's ratios into the previous ones.
	const float previousWidth = upscaling.dynamicResolutionWidthRatio, previousHeight = upscaling.dynamicResolutionHeightRatio;
	upscaling.ConfigureUpscaling(a_state, jitter);
	// A frame that does not draw the world is at full size from its start: the frozen background's composite runs before PostDisplay, and
	// with the world's ratios it would sample only the top-left part of the image.
	const auto& frame = RenderGraph::Frame::Driver::Current();
	const bool world = frame.kind == RenderGraph::Frame::Kind::World || (frame.kind == RenderGraph::Frame::Kind::FrozenWorld && frame.capture);
	if (static bool s_loggedWorld = false; world && !s_loggedWorld) {
		s_loggedWorld = true;
		AutoDynamicResolutionIniFix::LogEngineState("the first world frame");
	}
	Snapshot::FrameCamera::Ratios ratios;
	if (world)
		ratios = { upscaling.dynamicResolutionWidthRatio, upscaling.dynamicResolutionHeightRatio, previousWidth, previousHeight };
	Snapshot::FrameCamera::BeginRender(jitter, ratios);
}

void Upscaling::MenuManagerDrawInterfaceStartHook::thunk(int64_t a1)
{
	// Native: CS's UI point does this work (Scaleform::ReplaySnapshotUi).
	if (RenderGraph::Engine::Scaleform::OwnsUiPoint())
		return func(a1);

	auto& upscaling = globals::features::upscaling;

	upscaling.PostDisplay();
	globals::features::screenshotFeature.SnapshotCleanScene();

	auto& hdr = globals::features::hdrDisplay;
	if (hdr.loaded)
		hdr.SetUIBuffer();

	func(a1);
}

void Upscaling::Main_PostProcessing::thunk(RE::ImageSpaceManager* a_this, uint32_t a3, RE::RENDER_TARGET a_target, void* a_4, bool a_5)
{
	{
		const GpuFrameTimer::Section gpuSection("Post-processing");
		AroundEndOfFrame([&] { func(a_this, a3, a_target, a_4, a_5); });
	}
	GpuFrameTimer::NameSection("Interface and overlay");
}

void Upscaling::AroundEndOfFrame(const std::function<void()>& a_effects)
{
	FrameAnchors::Run(FrameAnchors::Anchor::PostProcessing);

	auto& upscaling = globals::features::upscaling;
	auto upscaleMethod = upscaling.FrameUpscaleMethod();

	// Keep markers, tagging and present on the same usable-window frame. The upscaler runs while the window is unfocused: the frame
	// renders at its size, so without it the window would show a frame no pass finished.
	const bool windowUsable = !Upscaling::IsWindowUnusable();

	// A frame whose schedule lacks the upscaler's passes draws as a suspended one: the engine's dynamic-resolution upsample, which
	// every post chain build holds, scales it. Upscaling without them would leave kMAIN at the render size with the ratios locked.
	const bool sdkMethod = upscaleMethod == UpscaleMethod::kFSR || upscaleMethod == UpscaleMethod::kXeSS || upscaleMethod == UpscaleMethod::kDLSS;
	ORGUpscaling::Trace(ORGUpscaling::kTracePostHook | (sdkMethod ? ORGUpscaling::kTraceSdkMethod : 0u) |
						(Upscaling::IsUpscalerSuspended() ? ORGUpscaling::kTraceSuspended : 0u));
	if (!Upscaling::IsUpscalerSuspended() && sdkMethod) {
		if (ORGUpscaling::Get().EvaluateScheduled()) {
			ORGUpscaling::Trace(ORGUpscaling::kTraceEvaluateScheduled | ORGUpscaling::kTracePerformed);
			upscaling.PerformUpscaling();
		} else
			NoteEvaluateLag();
	}
	// A world smaller than the display that the upscaler did not draw this frame: the display pair is sampled from it, and what draws after
	// reads the display size.
	if (ORGUpscaling::Get().RunDisplay()) {
		Snapshot::FrameCamera::OnFullResolution();
		globals::state->RefreshBufferDim();
	}

	// As the post chain's description (PostChain::Read): a suspended upscaler suspends TAA too, so the end-of-frame effects and the
	// description agree.
	Util::SetTemporal(upscaleMethod == UpscaleMethod::kTAA && !Upscaling::IsUpscalerSuspended());

	bool hdrLoaded = globals::features::hdrDisplay.loaded;
	if (hdrLoaded)
		globals::features::hdrDisplay.RedirectFramebuffer();

	a_effects();

	if (hdrLoaded)
		globals::features::hdrDisplay.RestoreFramebuffer();

	// kFRAMEBUFFER holds the finished scene, before the UI: the render graph's screenshot copy takes it here.
	globals::features::screenshotFeature.SnapshotCleanSceneOnGraph();
#if !defined(CS_RELEASE_PROFILE)
	FlickerScope::OnSceneReady();
#endif

	if (windowUsable && upscaling.IsFrameGenerationActive()) {
		const auto fgMethod = upscaling.GetFrameGenMethod();
		const bool presenterReady = FrameGen::ActivePresenter().Surface().ready;
		const bool fsrReady = fgMethod != FrameGenMethod::kFSR ||
		                      FrameGen::Controller::GetSingleton()->IsFSRPresenterReady();
		if (presenterReady && fsrReady)
			upscaling.PrepareFrameGeneration(upscaling.CaptureHudlessColor());
		else
			Streamline::NoteFrameGenSkip("the presenter is not ready");
	} else if (!windowUsable)
		Streamline::NoteFrameGenSkip("the game window is not the foreground window, or is minimized or being resized");

	Util::SetTemporal(false);
}

void Upscaling::Main_RenderPrecipitation::thunk()
{
	// Graph mode's occlusion maps make no engine render call (Snapshot::PrecipitationOcclusion), so they need no lock. The unlock is still
	// needed: ConfigureUpscaling locks dynamic resolution at the frame's start, and the world drawn after this point is scaled.
	// Readers of the lock (ImageSpace, Util::ConvertToDynamic) would take the frame as full resolution otherwise.
	if (RenderGraph::Engine::GraphMode()) {
		func();
		if (!RenderGraph::Engine::Native::Active())
			CS_ENGINE_READ(GraphicsState, Other, globals::game::graphicsState)->GetRuntimeData().dynamicResolutionLock = 0;
		Snapshot::FrameCamera::SetLocked(false);
		return;
	}
	// D3D11: locks dynamic resolution in engine state around the engine's precipitation render.
	auto& runtimeData = CS_ENGINE_READ(GraphicsState, Other, globals::game::graphicsState)->GetRuntimeData();
	runtimeData.dynamicResolutionLock = 1;
	func();
	runtimeData.dynamicResolutionLock = 0;
}

void Upscaling::BSFaceGenManager_UpdatePendingCustomizationTextures::thunk()
{
	// Native never sets the engine's ratios, so its face textures are drawn at full size already.
	if (RenderGraph::Engine::Native::Active()) {
		func();
		return;
	}
	// Writes engine state: locks dynamic resolution around the engine's face texture update.
	auto& runtimeData = CS_ENGINE_READ(GraphicsState, Other, globals::game::graphicsState)->GetRuntimeData();
	runtimeData.dynamicResolutionLock = 1;
	func();
	runtimeData.dynamicResolutionLock = 0;
}
