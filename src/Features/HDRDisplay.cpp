#include "HDRDisplay.h"
#include "EnginePorts/Tripwire/ForeignDraws.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/Publication.h"

#include "PCH.h"

#include "Buffer.h"
#include "Effects11.h"
#include "Features/HDRDisplay/ORGHDRDisplay.h"
#include "Globals.h"
#include "I18n/I18n.h"
#include "LinearLighting.h"
#include "Menu.h"
#include "Utils/VersionedRelocation.h"
#include "PostProcessing.h"
#include "EnginePorts/Engine.h"
#include "EnginePorts/Scaleform/Scaleform.h"
#include "EnginePorts/Targets/EngineTargets.h"
#include "EnginePorts/Tripwire/Tripwire.h"
#include "RenderGraph/Frame/Variables.h"
#include "RenderGraph/Native/Native.h"
#include "RenderGraph/Native/PluginPresents.h"
#include "ScreenshotFeature.h"
#include "ShaderCache.h"
#include "State.h"
#include "Upscaling.h"
#include "Upscaling/DXVKInterop.h"
#include "Upscaling/FramePresenter.h"
#include "Upscaling/PresentationRevision.h"
#include "Util.h"
#include "Utils/NativeHooks.h"
#include "Utils/Wine.h"
#include <algorithm>
#include <dxgi1_4.h>
#include <dxgi1_6.h>
#include <imgui.h>

// Engine/UiTargets.h (lane P): kFRAMEBUFFER's field texture once the engine target set holds it, else null.
namespace RenderGraph::Engine::UiTargets
{
	ID3D11Texture2D* BackBufferTexture();
}

#define I18N_KEY_PREFIX "feature.hdr_display."

// Win11 24H2 display config types. Compat_ prefix avoids collision with SDK enum members.
typedef enum
{
	Compat_DISPLAYCONFIG_ADVANCED_COLOR_MODE_SDR = 0,
	Compat_DISPLAYCONFIG_ADVANCED_COLOR_MODE_WCG = 1,
	Compat_DISPLAYCONFIG_ADVANCED_COLOR_MODE_HDR = 2
} Compat_DISPLAYCONFIG_ADVANCED_COLOR_MODE;

typedef struct Compat_DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO_2
{
	DISPLAYCONFIG_DEVICE_INFO_HEADER header;
	union
	{
		struct
		{
			UINT32 advancedColorSupported: 1;
			UINT32 advancedColorActive: 1;
			UINT32 reserved1: 1;
			UINT32 advancedColorLimitedByPolicy: 1;
			UINT32 highDynamicRangeSupported: 1;
			UINT32 highDynamicRangeUserEnabled: 1;
			UINT32 wideColorSupported: 1;
			UINT32 wideColorUserEnabled: 1;
			UINT32 reserved: 24;
		};
		UINT32 value;
	};
	DISPLAYCONFIG_COLOR_ENCODING colorEncoding;
	UINT32 bitsPerColorChannel;
	Compat_DISPLAYCONFIG_ADVANCED_COLOR_MODE activeColorMode;
} Compat_DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO_2;

static constexpr DISPLAYCONFIG_DEVICE_INFO_TYPE kDisplayConfigGetAdvancedColorInfo2 =
	static_cast<DISPLAYCONFIG_DEVICE_INFO_TYPE>(15);

// HDR display detection
// Credits: Luma Framework by Filippo Tarpini (MIT License)
// https://github.com/Filoppi/Luma-Framework/blob/f1fbc2a36f2d24fd551721ce90f26821a8e754c1/Source/Core/utils/display.hpp
namespace
{
	// Returns the GDI device name for the swap chain's output via GetContainingOutput.
	// Returns false if the output cannot be determined (e.g. Streamline wraps the swap chain).
	bool GetSwapChainOutputDeviceName(IDXGISwapChain* swapChain, WCHAR (&outDeviceName)[32])
	{
		winrt::com_ptr<IDXGIOutput> output;
		if (FAILED(swapChain->GetContainingOutput(output.put())))
			return false;
		DXGI_OUTPUT_DESC desc{};
		if (FAILED(output->GetDesc(&desc)))
			return false;
		wcsncpy_s(outDeviceName, desc.DeviceName, _TRUNCATE);
		// DeviceName is ASCII (e.g. "\\.\DISPLAY1") — safe to log as narrow string
		char narrowName[32]{};
		WideCharToMultiByte(CP_UTF8, 0, desc.DeviceName, -1, narrowName, sizeof(narrowName), nullptr, nullptr);
		logger::debug("[HDR] Swap chain output device: {}", narrowName);
		return true;
	}

	bool GetDisplayConfigPathInfo(IDXGISwapChain* swapChain, DISPLAYCONFIG_PATH_INFO& outPathInfo)
	{
		WCHAR deviceName[32]{};
		if (!GetSwapChainOutputDeviceName(swapChain, deviceName))
			return false;

		uint32_t pathCount, modeCount;
		if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount) != ERROR_SUCCESS)
			return false;

		std::vector<DISPLAYCONFIG_PATH_INFO> paths(pathCount);
		std::vector<DISPLAYCONFIG_MODE_INFO> modes(modeCount);
		if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &pathCount, paths.data(), &modeCount, modes.data(), nullptr) != ERROR_SUCCESS)
			return false;

		for (auto& pathInfo : paths) {
			// DISPLAYCONFIG_SOURCE_IN_USE skips inactive sources (disconnected displays)
			if (!(pathInfo.flags & DISPLAYCONFIG_PATH_ACTIVE) ||
				!(pathInfo.sourceInfo.statusFlags & DISPLAYCONFIG_SOURCE_IN_USE))
				continue;

			// QDC_ONLY_ACTIVE_PATHS excludes virtual-mode paths; no index selection needed
			DISPLAYCONFIG_SOURCE_DEVICE_NAME sourceName{};
			sourceName.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
			sourceName.header.size = sizeof(sourceName);
			sourceName.header.adapterId = pathInfo.sourceInfo.adapterId;
			sourceName.header.id = pathInfo.sourceInfo.id;
			if (DisplayConfigGetDeviceInfo(&sourceName.header) == ERROR_SUCCESS) {
				if (wcscmp(sourceName.viewGdiDeviceName, deviceName) == 0) {
					outPathInfo = pathInfo;
					return true;
				}
			}
		}
		return false;
	}

	bool IsHDRSupportedAndEnabled(IDXGISwapChain* swapChain, bool& supported, bool& enabled)
	{
		supported = false;
		enabled = false;

		DISPLAYCONFIG_PATH_INFO pathInfo{};
		if (!GetDisplayConfigPathInfo(swapChain, pathInfo)) {
			// GetContainingOutput fails under frame-gen wrappers. Fall back to enumerating
			// the device adapter's outputs by HMONITOR. Only detects active HDR, not capable.
			HWND outputWindow = nullptr;
			DXGI_SWAP_CHAIN_DESC scDescFull{};
			if (SUCCEEDED(swapChain->GetDesc(&scDescFull)))
				outputWindow = scDescFull.OutputWindow;

			HMONITOR hMonitor = outputWindow ? MonitorFromWindow(outputWindow, MONITOR_DEFAULTTONEAREST) : nullptr;
			if (!hMonitor) {
				logger::warn("[HDR] HDR detection failed - cannot determine monitor from swap chain OutputWindow");
				return false;
			}

			// Enumerate outputs on the device's own adapter; avoids touching other GPUs.
			winrt::com_ptr<IDXGIDevice> dxgiDevice;
			winrt::com_ptr<IDXGIAdapter> adapter;
			if (globals::d3d::device &&
				SUCCEEDED(globals::d3d::device->QueryInterface(IID_PPV_ARGS(dxgiDevice.put()))) &&
				SUCCEEDED(dxgiDevice->GetAdapter(adapter.put()))) {
				for (UINT oi = 0;; ++oi) {
					winrt::com_ptr<IDXGIOutput> out;
					HRESULT hr = adapter->EnumOutputs(oi, out.put());
					if (hr == DXGI_ERROR_NOT_FOUND)
						break;
					if (FAILED(hr)) {
						logger::debug("[HDR] EnumOutputs failed: hr=0x{:08X}", static_cast<unsigned>(hr));
						break;
					}
					DXGI_OUTPUT_DESC outDesc{};
					if (FAILED(out->GetDesc(&outDesc)) || outDesc.Monitor != hMonitor)
						continue;
					winrt::com_ptr<IDXGIOutput6> out6;
					if (SUCCEEDED(out->QueryInterface(IID_PPV_ARGS(out6.put())))) {
						DXGI_OUTPUT_DESC1 desc1{};
						if (SUCCEEDED(out6->GetDesc1(&desc1))) {
							enabled = desc1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
							supported = enabled;
							logger::debug("[HDR] DXGI fallback detection: colorSpace={}", static_cast<int>(desc1.ColorSpace));
							return true;
						}
					}
				}
			}
			logger::warn("[HDR] HDR detection failed - cannot determine monitor (Streamline/frame-gen?)");
			return false;
		}

		// Try Windows 11 24H2+ API first - directly reports HDR hardware capability
		// Credits: renodx by clshortfuse (MIT License)
		// https://github.com/clshortfuse/renodx/blob/01f3739685ba8f850d82fb1a11a5ec1104e6b1b8/src/games/hollowknight-silksong/addon.cpp#L545
		Compat_DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO_2 colorInfo2{};
		colorInfo2.header.type = kDisplayConfigGetAdvancedColorInfo2;
		colorInfo2.header.size = sizeof(colorInfo2);
		colorInfo2.header.adapterId = pathInfo.targetInfo.adapterId;
		colorInfo2.header.id = pathInfo.targetInfo.id;
		if (DisplayConfigGetDeviceInfo(&colorInfo2.header) == ERROR_SUCCESS) {
			supported = colorInfo2.highDynamicRangeSupported != 0;
			enabled = colorInfo2.activeColorMode == Compat_DISPLAYCONFIG_ADVANCED_COLOR_MODE_HDR;
			UINT32 hdrSupported = colorInfo2.highDynamicRangeSupported;
			UINT32 activeMode = static_cast<UINT32>(colorInfo2.activeColorMode);
			logger::debug("[HDR] Win11 24H2 detection: highDynamicRangeSupported={}, activeColorMode={}", hdrSupported, activeMode);
			return true;
		}

		// Fallback for older Windows versions
		DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO colorInfo{};
		colorInfo.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO;
		colorInfo.header.size = sizeof(colorInfo);
		colorInfo.header.adapterId = pathInfo.targetInfo.adapterId;
		colorInfo.header.id = pathInfo.targetInfo.id;
		if (DisplayConfigGetDeviceInfo(&colorInfo.header) == ERROR_SUCCESS) {
			supported = colorInfo.advancedColorSupported != 0;

			DXGI_COLOR_SPACE_TYPE swapChainOutputColorSpace = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
			{
				winrt::com_ptr<IDXGIOutput> containingOutput;
				if (SUCCEEDED(swapChain->GetContainingOutput(containingOutput.put()))) {
					winrt::com_ptr<IDXGIOutput6> out6;
					if (SUCCEEDED(containingOutput->QueryInterface(IID_PPV_ARGS(out6.put())))) {
						DXGI_OUTPUT_DESC1 desc1{};
						if (SUCCEEDED(out6->GetDesc1(&desc1)))
							swapChainOutputColorSpace = desc1.ColorSpace;
					}
				}
			}

			enabled = (colorInfo.advancedColorEnabled != 0) && (swapChainOutputColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
			UINT32 advancedSupported = colorInfo.advancedColorSupported;
			UINT32 advancedEnabled = colorInfo.advancedColorEnabled;
			int colorSpaceInt = static_cast<int>(swapChainOutputColorSpace);
			logger::debug("[HDR] Legacy detection: advancedColorSupported={}, advancedColorEnabled={}, swapChainColorSpace={}, enabled={}",
				advancedSupported, advancedEnabled, colorSpaceInt, enabled);
			return true;
		}

		return false;
	}

	// Hook structs for the HDR pipeline - installed in PostPostLoad when Upscaling is not loaded.
	// When Upscaling IS loaded, it installs equivalent hooks covering the same addresses.
	struct HDR_Main_UpdateJitter
	{
		static void thunk(RE::BSGraphics::State* a_state)
		{
			NativeHooks::Fired<HDR_Main_UpdateJitter>();
			globals::features::hdrDisplay.BeginRenderFrame();
			func(a_state);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct HDR_Main_PostProcessing
	{
		static void thunk(RE::ImageSpaceManager* a_this, uint32_t a3, RE::RENDER_TARGET a_target, void* a_4, bool a_5)
		{
			auto* hdr = &globals::features::hdrDisplay;
			hdr->RedirectFramebuffer();
			func(a_this, a3, a_target, a_4, a_5);
			hdr->RestoreFramebuffer();
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct HDR_MenuManagerDrawInterfaceStartHook
	{
		static void thunk(int64_t a1)
		{
			// Native: CS's UI point does this work (Scaleform::ReplaySnapshotUi).
			if (RenderGraph::Engine::Scaleform::OwnsUiPoint())
				return func(a1);
			globals::features::screenshotFeature.SnapshotCleanScene();
			globals::features::hdrDisplay.SetUIBuffer();
			func(a1);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	// Bink movies draw into kFRAMEBUFFER outside both redirects, so ApplyHDR would overwrite them.
	// Route the draw into the UI buffer like the interface; the Present path undoes it.
	struct HDR_Movie_Draw
	{
		static void thunk(void* a_movie)
		{
			globals::features::hdrDisplay.PrepareMovieDraw();
			func(a_movie);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
}

bool HDRDisplay::isHDRMonitor = false;
bool HDRDisplay::isHDRCapableMonitor = false;
bool HDRDisplay::wasExclusiveFullscreen = false;
HDRDisplay::HostHdr HDRDisplay::hostHdr = HDRDisplay::HostHdr::kNone;
bool HDRDisplay::hostSnap = false;
std::string HDRDisplay::hostWaylandSocket;

void HDRDisplay::DiagnoseHostHdr()
{
	hostHdr = HostHdr::kNone;
	if (isHDRMonitor || !Util::Wine::Running())
		return;
	const auto wine = Util::Wine::Detect();
	if (wine.host != "Linux")
		return;
	hostSnap = wine.snap;
	hostWaylandSocket = wine.waylandSocket;
	const auto hdr10 = FrameGen::ActivePresenter().OutputTakesHdr10();
	if (hdr10.value_or(false))
		hostHdr = HostHdr::kOutputTakesHdr10;
	else if (wine.gamescope)
		hostHdr = HostHdr::kGamescopeSdr;
	else if (wine.display == Util::Wine::Display::kX11)
		hostHdr = wine.waylandRequested ? HostHdr::kWaylandUnreachable : wine.waylandSession ? HostHdr::kX11OnWaylandDesktop :
		                                                                                         HostHdr::kX11Desktop;
	else if (wine.display == Util::Wine::Display::kWayland)
		hostHdr = HostHdr::kWaylandNoHdr10;
	else
		hostHdr = HostHdr::kUnknown;
	const char* display = wine.display == Util::Wine::Display::kX11 ? "X11" : wine.display == Util::Wine::Display::kWayland ? "Wayland" :
	                                                                                                                         "unknown";
	logger::info("[HDR] Wine {} on {}: display server {}, WINE_GRAPHICS_DRIVER wayland {}, Wayland session {} ({}), gamescope {}, snap {}, "
				 "swap chain HDR10 {}",
		wine.version, wine.host, display, wine.waylandRequested, wine.waylandSession, wine.waylandSocket.empty() ? "-" : wine.waylandSocket,
		wine.gamescope, wine.snap, hdr10 ? (*hdr10 ? "yes" : "no") : "unknown");
	logger::info("[HDR] {}", HostHdrMessage());
}

std::string HDRDisplay::HostHdrMessage()
{
	// The snap's sandbox replaces XDG_RUNTIME_DIR and links no Wayland socket into it, so Proton's Wayland mode needs the host's path.
	const auto snapHint = [] {
		if (!hostSnap)
			return std::string();
		return " " + I18n::GetSingleton()->Format(TKEY("host_hdr_snap"), { { "socket", hostWaylandSocket.empty() ? "/run/user/<uid>/wayland-0" : hostWaylandSocket } },
						 "Steam runs as a snap, whose sandbox does not reach the Wayland socket: also add WAYLAND_DISPLAY={socket} to the launch options.");
	};
	switch (hostHdr) {
	case HostHdr::kOutputTakesHdr10:
		return T(TKEY("host_hdr_output_hdr10"), "The game window can present HDR10, but Wine reports no HDR display. If HDR is on in the desktop's display settings, use Advanced to enable HDR.");
	case HostHdr::kGamescopeSdr:
		return T(TKEY("host_hdr_gamescope"), "The game runs in gamescope without HDR. Start gamescope with --hdr-enabled, with HDR on in the desktop's display settings.");
	case HostHdr::kWaylandUnreachable:
		return T(TKEY("host_hdr_wayland_unreachable"), "Proton's Wayland mode is on, but Wine could not reach the Wayland compositor and draws through XWayland, which has no HDR.") + snapHint();
	case HostHdr::kX11OnWaylandDesktop:
		return T(TKEY("host_hdr_xwayland"), "Wine draws through XWayland, which has no HDR. For HDR, add PROTON_ENABLE_WAYLAND=1 PROTON_ENABLE_HDR=1 to the game's launch options (needs a Proton with Wayland support) and turn on HDR in the desktop's display settings.") + snapHint();
	case HostHdr::kX11Desktop:
		return T(TKEY("host_hdr_x11"), "The desktop is an X11 session, which has no HDR. HDR needs a Wayland desktop with HDR on, or gamescope with --hdr-enabled.");
	case HostHdr::kWaylandNoHdr10:
		return T(TKEY("host_hdr_wayland_no_hdr10"), "Wine draws through Wayland, but the GPU's Vulkan driver offers no HDR10 for the game window. Turn on HDR in the desktop's display settings and restart the game. If it is on, the driver has no Wayland HDR: NVIDIA needs an HDR Vulkan layer (such as VK_hdr_layer) or a driver that supports it.");
	case HostHdr::kUnknown:
		return T(TKEY("host_hdr_unknown"), "Running under Wine. HDR needs Proton's Wayland mode (PROTON_ENABLE_WAYLAND=1 PROTON_ENABLE_HDR=1 in the launch options) and HDR on in the desktop's display settings.");
	default:
		return {};
	}
}

bool HDRDisplay::DetectHDR()
{
	if (!globals::d3d::swapChain) {
		isHDRMonitor = false;
		isHDRCapableMonitor = false;
		return false;
	}

	bool hdrSupported = false;
	bool hdrEnabled = false;

	IsHDRSupportedAndEnabled(globals::d3d::swapChain, hdrSupported, hdrEnabled);

	isHDRMonitor = hdrEnabled;
	isHDRCapableMonitor = hdrSupported;
	logger::info("[HDR] HDR display detection: supported={}, enabled={}", hdrSupported, hdrEnabled);
	DiagnoseHostHdr();
	return hdrEnabled;
}

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	HDRDisplay::Settings,
	enableHDR,
	hdrPaperWhite,
	hdrPeakNits,
	hdrUIBrightness,
	dontShowHDRWarning,
	hdrAutoDetected);

void HDRDisplay::DrawSettings()
{
	auto hdrWarningPopupTitle = std::format("{}##HDRDisplay", T(TKEY("warning_popup_title"), "HDR Warning"));

	if (isHDRMonitor) {
		Util::Text::Success(T(TKEY("display_detected"), "HDR Display Detected"));
	} else if (isHDRCapableMonitor) {
		Util::Text::Warning(T(TKEY("capable_display_windows_hdr_off"), "HDR Capable Display (Windows HDR is off)"));
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextUnformatted(T(TKEY("capable_display_windows_hdr_off_tooltip_0"), "Your monitor supports HDR, but Windows HDR is currently disabled."));
			ImGui::TextUnformatted(T(TKEY("capable_display_windows_hdr_off_tooltip_1"), "Enable HDR in Windows Display Settings to allow auto-detection."));
		}
	} else {
		Util::Text::Warning(T(TKEY("sdr_display_not_detected"), "SDR Display (HDR not detected)"));
	}
	if (!isHDRMonitor && hostHdr != HostHdr::kNone) {
		const auto message = HostHdrMessage();
		if (hostHdr == HostHdr::kOutputTakesHdr10)
			Util::Text::WrappedInfo("%s", message.c_str());
		else
			Util::Text::WrappedWarning("%s", message.c_str());
	}

	const bool isExclusiveFullscreen = globals::features::upscaling.loaded ? !globals::features::upscaling.isWindowed : wasExclusiveFullscreen;

	if (isExclusiveFullscreen) {
		ImGui::Spacing();
		Util::Text::WrappedWarning(T(TKEY("exclusive_fullscreen_warning"), "WARNING: Exclusive Fullscreen detected."));
		Util::Text::WrappedWarning(T(TKEY("exclusive_fullscreen_warning_detail"), "HDR is not compatible with Exclusive Fullscreen and may not work correctly. Switch to Borderless Windowed mode for proper HDR support."));
		ImGui::Spacing();
	}

	ImGui::Spacing();

	bool oldEnableHDR;
	bool currentEnableHDR;
	{
		std::lock_guard<std::mutex> lock(settingsMutex);
		oldEnableHDR = settings.enableHDR;
		currentEnableHDR = settings.enableHDR;
	}

	// Disable the checkbox only when no HDR monitor is detected AND HDR is not already on
	// (allow disabling HDR even on SDR if it was enabled from saved settings).
	if (!isHDRMonitor && !currentEnableHDR) {
		ImGui::BeginDisabled();
	}

	if (ImGui::Checkbox(T(TKEY("enable_hdr"), "Enable HDR"), &currentEnableHDR)) {
		{
			std::lock_guard<std::mutex> lock(settingsMutex);
			settings.enableHDR = currentEnableHDR;
			if (settings.enableHDR && !oldEnableHDR) {
				logger::info("HDR: enableHDR requested: true");
			} else if (!settings.enableHDR && oldEnableHDR) {
				logger::info("HDR: enableHDR requested: false");
			}
		}
	}

	if (!isHDRMonitor && !oldEnableHDR) {
		ImGui::EndDisabled();
	}

	if (auto _tt = Util::HoverTooltipWrapper()) {
		if (isHDRMonitor) {
			ImGui::TextUnformatted(T(TKEY("enable_hdr_tooltip"), "Enable HDR output. Matches vanilla visuals with extended dynamic range."));
		} else if (isHDRCapableMonitor) {
			ImGui::TextUnformatted(T(TKEY("enable_hdr_tooltip_windows_off"), "Monitor supports HDR but Windows HDR is off. Enable HDR in Windows Display Settings, then restart the game."));
		} else {
			ImGui::TextUnformatted(T(TKEY("enable_hdr_tooltip_not_detected"), "HDR display not detected. Use Advanced button to override."));
		}
	}

	// Advanced override button — shown when HDR is neither active nor auto-detected
	if (!isHDRMonitor && !oldEnableHDR) {
		ImGui::SameLine();
		if (Util::Button(T(TKEY("advanced"), "Advanced"))) {
			bool dontShowWarning;
			{
				std::lock_guard<std::mutex> lock(settingsMutex);
				dontShowWarning = settings.dontShowHDRWarning;
			}
			if (!dontShowWarning) {
				pendingHDREnable = true;
				showHDRWarningPopup = true;
				ImGui::OpenPopup(hdrWarningPopupTitle.c_str());
			} else {
				// User previously dismissed warnings, enable directly
				{
					std::lock_guard<std::mutex> lock(settingsMutex);
					settings.enableHDR = true;
					logger::info("HDR: enableHDR requested: true (advanced override, warning suppressed)");
				}
			}
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			if (isHDRCapableMonitor) {
				ImGui::TextUnformatted(T(TKEY("advanced_tooltip_enable_windows_hdr"), "Enable Windows HDR instead of forcing it here."));
			} else {
				ImGui::TextUnformatted(T(TKEY("advanced_tooltip_force_enable"), "Force enable HDR even without detection (not recommended)."));
			}
		}
	}

	{
		std::lock_guard<std::mutex> lock(settingsMutex);
		if (!isHDRMonitor && settings.enableHDR) {
			ImGui::Spacing();
			Util::Text::WrappedWarning(T(TKEY("enabled_without_detected_display"), "HDR is enabled but no HDR display was detected."));
		}
	}

	if (auto popup = Util::CenteredPopupModal(hdrWarningPopupTitle.c_str(), &showHDRWarningPopup, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoMove)) {
		// Prevent background dimming by pushing lower modal dimming
		ImGui::PushStyleVar(ImGuiStyleVar_PopupBorderSize, 1.0f);

		Util::Text::Warning(T(TKEY("force_enable_hdr_warning"), "WARNING: Force Enable HDR"));
		ImGui::Separator();
		ImGui::Spacing();
		Util::Text::WrappedWarning(T(TKEY("force_enable_hdr_detected_warning"), "HDR was not detected on your monitor."));
		Util::Text::WrappedWarning(T(TKEY("force_enable_hdr_sdr_warning"), "The game will look VERY WRONG on an SDR (standard) display."));
		ImGui::Spacing();
		ImGui::TextWrapped("%s", T(TKEY("force_enable_hdr_confirm"), "Only proceed if you have an HDR-capable display that was not detected correctly."));
		ImGui::Spacing();
		ImGui::Separator();
		ImGui::Spacing();

		const auto buttonWidthForLabel = [](const char* label) {
			return ImGui::CalcTextSize(label).x + ImGui::GetStyle().FramePadding.x * 2.0f;
		};
		const char* forceEnableLabel = T(TKEY("force_enable_hdr"), "Force Enable HDR");
		const char* cancelLabel = T(TKEY("cancel"), "Cancel");
		const float buttonWidth = std::max({ ThemeManager::Constants::POPUP_BUTTON_WIDTH * Util::GetUIScale(),
			buttonWidthForLabel(forceEnableLabel),
			buttonWidthForLabel(cancelLabel) });

		if (Util::Button(forceEnableLabel, ImVec2(buttonWidth, 0))) {
			{
				std::lock_guard<std::mutex> lock(settingsMutex);
				settings.enableHDR = true;
				logger::info("HDR: enableHDR requested: true (forced override)");
			}
			showHDRWarningPopup = false;
			pendingHDREnable = false;
			ImGui::CloseCurrentPopup();
		}
		ImGui::SameLine();
		if (Util::Button(cancelLabel, ImVec2(buttonWidth, 0))) {
			{
				std::lock_guard<std::mutex> lock(settingsMutex);
				settings.enableHDR = false;
			}
			showHDRWarningPopup = false;
			pendingHDREnable = false;
			ImGui::CloseCurrentPopup();
		}

		ImGui::Spacing();
		ImGui::Separator();
		ImGui::Spacing();

		bool dontShowWarning;
		{
			std::lock_guard<std::mutex> lock(settingsMutex);
			dontShowWarning = settings.dontShowHDRWarning;
		}
		ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(ImGui::GetStyle().FramePadding.x, ImGui::GetStyle().FramePadding.y * 0.5f));
		ImGui::SetWindowFontScale(0.9f);
		if (ImGui::Checkbox(T(TKEY("dont_show_again"), "Don't show me this again"), &dontShowWarning)) {
			std::lock_guard<std::mutex> lock(settingsMutex);
			settings.dontShowHDRWarning = dontShowWarning;
		}
		ImGui::SetWindowFontScale(1.0f);
		ImGui::PopStyleVar();

		ImGui::PopStyleVar();
	}

	bool isHDREnabled;
	{
		std::lock_guard<std::mutex> lock(settingsMutex);
		isHDREnabled = settings.enableHDR;
	}

	if (isHDREnabled) {
		ImGui::Spacing();

		uint oldPaperWhite;
		uint currentPaperWhite;
		uint oldPeakNits;
		uint currentPeakNits;
		{
			std::lock_guard<std::mutex> lock(settingsMutex);
			oldPaperWhite = settings.hdrPaperWhite;
			currentPaperWhite = settings.hdrPaperWhite;
			oldPeakNits = settings.hdrPeakNits;
			currentPeakNits = settings.hdrPeakNits;
		}

		ImGui::SliderInt(T(TKEY("paper_white_nits"), "Paper White (nits)"), reinterpret_cast<int*>(&currentPaperWhite), 80, 500);
		{
			std::lock_guard<std::mutex> lock(settingsMutex);
			if (currentPaperWhite >= settings.hdrPeakNits) {
				currentPaperWhite = settings.hdrPeakNits - 1;
			}
			settings.hdrPaperWhite = currentPaperWhite;
			if (oldPaperWhite != settings.hdrPaperWhite) {
				UpdateHDRData();
			}
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextUnformatted(T(TKEY("paper_white_tooltip_0"), "How bright SDR white appears on your HDR display."));
			ImGui::TextUnformatted(T(TKEY("paper_white_tooltip_1"), "203 nits is the ITU BT.2408 reference. Increase for a brighter image."));
		}

		// Under AutoHDR, show the capped range without overwriting the stored native peak unless edited
		const bool autoHDRActive = globals::features::effects11.ReplacedTonemapperThisFrame();
		const uint peakSliderMax = autoHDRActive ? kAutoHDRMaxNits : kHdrPeakNitsMax;
		int displayedPeakNits = static_cast<int>(std::min(currentPeakNits, peakSliderMax));
		// Logarithmic spreads the common 600-1000 nit range across more of the native slider
		if (ImGui::SliderInt(T(TKEY("peak_brightness_nits"), "Peak Brightness (nits)"), &displayedPeakNits, kHdrPeakNitsMin, peakSliderMax, "%d",
				autoHDRActive ? ImGuiSliderFlags_None : ImGuiSliderFlags_Logarithmic))
			currentPeakNits = static_cast<uint>(displayedPeakNits);
		{
			std::lock_guard<std::mutex> lock(settingsMutex);
			if (currentPeakNits <= settings.hdrPaperWhite) {
				currentPeakNits = settings.hdrPaperWhite + 1;
			}
			settings.hdrPeakNits = currentPeakNits;
			if (oldPeakNits != settings.hdrPeakNits) {
				UpdateHDRData();
			}
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextUnformatted(T(TKEY("peak_brightness_tooltip_0"), "Maximum brightness your display can produce."));
			ImGui::TextUnformatted(T(TKEY("peak_brightness_tooltip_1"), "Set to match your display's actual peak brightness."));
		}

		if (autoHDRActive)
			Util::Text::WrappedWarning(T(TKEY("auto_hdr_peak_cap"), "Effects11 AutoHDR is active: peak brightness is capped at %u nits."), kAutoHDRMaxNits);

		if (!cachedDisplayLuminanceValid) {
			ImGui::TextDisabled("%s", T(TKEY("display_reports_unavailable"), "Display luminance: not reported by the driver"));
		} else if (!cachedDisplayIsHDR) {
			ImGui::TextDisabled(T(TKEY("display_reports_sdr"), "Display is in SDR mode; its advertised %.0f nits is EDID metadata, not a measured capability"),
				cachedDisplayMaxLuminance);
		} else {
			ImGui::TextDisabled(T(TKEY("display_reports_max_nits"), "Display reports: %.0f nits max"), cachedDisplayMaxLuminance);
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextUnformatted(T(TKEY("display_reports_max_nits_tooltip_0"), "Reported by OS/driver (DXGI MaxLuminance), not a direct meter reading."));
			ImGui::TextUnformatted(T(TKEY("display_reports_max_nits_tooltip_1"), "It may be EDID metadata and can differ from real highlight peak output."));
			ImGui::TextUnformatted(T(TKEY("display_reports_max_nits_tooltip_2"), "Treat this as a starting point and tune Peak Brightness as needed."));
		}
	}

	// UI brightness slider - only shown when HDR is enabled
	ImGui::Spacing();
	{
		std::lock_guard<std::mutex> lock(settingsMutex);
		if (settings.enableHDR) {
			float oldUIBrightness = settings.hdrUIBrightness;
			float currentUIBrightness = settings.hdrUIBrightness;

			ImGui::SliderFloat(T(TKEY("ui_brightness_multiplier"), "UI Brightness Multiplier"), &currentUIBrightness, 0.5f, 5.0f, "%.2fx");
			if (oldUIBrightness != currentUIBrightness) {
				settings.hdrUIBrightness = currentUIBrightness;
				UpdateHDRData();
			}
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::TextUnformatted(T(TKEY("ui_brightness_multiplier_tooltip_0"), "UI brightness = Paper White x this multiplier in HDR mode."));
				ImGui::TextUnformatted(T(TKEY("ui_brightness_multiplier_tooltip_1"), "1.00x = UI renders at Paper White brightness. Higher values make UI brighter relative to scene content."));
				ImGui::TextUnformatted(T(TKEY("ui_brightness_multiplier_tooltip_2"), "Note: Main menu and loading screens always render at Paper White brightness."));
			}
		}
	}
}

#undef I18N_KEY_PREFIX

void HDRDisplay::SaveSettings(json& o_json)
{
	std::lock_guard<std::mutex> lock(settingsMutex);
	o_json = settings;
}

void HDRDisplay::LoadSettings(json& o_json)
{
	std::lock_guard<std::mutex> lock(settingsMutex);

	settings = o_json;
	settings.hdrPeakNits = std::clamp(settings.hdrPeakNits, kHdrPeakNitsMin, kHdrPeakNitsMax);
	settings.hdrPaperWhite = std::clamp(settings.hdrPaperWhite, 80u, settings.hdrPeakNits - 1);
	if (!std::isfinite(settings.hdrUIBrightness))
		settings.hdrUIBrightness = 1.0f;

	// Defer auto-detection to SetupResources where the swap chain is available.
	// DetectHDR() needs globals::d3d::swapChain which isn't valid during early plugin init.
	// hdrAutoDetected starts false in defaults and is only set true after auto-detect
	// completes in SetupResources, so this correctly triggers on first launch even
	// when the default config was auto-generated with enableHDR: false.
	if (!settings.hdrAutoDetected) {
		pendingAutoDetect = true;
		logger::info("[HDR] Auto-detection not yet run - deferring to SetupResources");
	}

}

void HDRDisplay::RestoreDefaultSettings()
{
	bool hdrMonitor = DetectHDR();
	settings.enableHDR = hdrMonitor;
	settings.hdrPaperWhite = 203;
	settings.hdrPeakNits = 1000;
	settings.hdrUIBrightness = 1.0f;
	settings.dontShowHDRWarning = false;
}

void HDRDisplay::PreCreateRenderTargets()
{
	// Skyrim's ini setting that makes its HDR render targets 16-bit float. It is set here, before the targets exist, since the prefs
	// ini is read after plugin load and may clear it. It follows HDR's setting: forced on without HDR, the main target became
	// 64-bit (about 2 ms a frame on an RX 6600). Off also clears a value an earlier SkyrimPrefs.ini write left.
	auto setting = CS_ENGINE_READ(Ini, Other, RE::GetINISetting("bUse64bitsHDRRenderTarget:Display"));
	if (setting) {
		bool enableHDR = false;
		{
			std::lock_guard lock(settingsMutex);
			enableHDR = settings.enableHDR;
		}
		// Graph modes: the session's first value stays, so kMAIN's format never changes at a later target set (a fatal shape change).
		static std::optional<bool> s_first;
		if (RenderGraph::Engine::GraphMode()) {
			if (!s_first)
				s_first = enableHDR;
			enableHDR = *s_first;
		}
		setting->data.b = enableHDR;
		logger::info("[HDR Display] bUse64bitsHDRRenderTarget set to {}, as HDR is", enableHDR);
	} else {
		logger::warn("[HDR Display] bUse64bitsHDRRenderTarget ini setting not found");
	}
}

namespace
{
	// The engine targets HDR upgrades to R16G16B16A16_FLOAT (UpgradeLDRRenderTargets), and plans for ORG (PostPostLoad).
	constexpr RE::RENDER_TARGETS::RENDER_TARGET kLDRTargets[] = {
		RE::RENDER_TARGETS::kLDR_DOWNSAMPLE0,
		RE::RENDER_TARGETS::kLDR_BLURSWAP,
		RE::RENDER_TARGETS::kBLURFULL_BUFFER,
		RE::RENDER_TARGETS::kIMAGESPACE_TEMP_COPY,
		RE::RENDER_TARGETS::kIMAGESPACE_TEMP_COPY2,
		// TAA's feedback luma is game gamma, which exceeds 1.0 above paper white under HDR. On the graph these plans give
		// ImageSpace::TAAHistory0/1 their format (they are made like kTEMPORAL_AA_ACCUMULATION_1).
		RE::RENDER_TARGETS::kTEMPORAL_AA_ACCUMULATION_1,
		RE::RENDER_TARGETS::kTEMPORAL_AA_ACCUMULATION_2,
		RE::RENDER_TARGETS::kTEMPORAL_AA_UI_ACCUMULATION_1,
		RE::RENDER_TARGETS::kTEMPORAL_AA_UI_ACCUMULATION_2,
	};

	/**
	* @brief The HDR setting and the frame's HDR target as frame variables. Written every frame, so only a change
	* is an event. The setting is also the swap chain's colour space, so a revision that changes it waits for the swap chain.
	*/
	void RaiseHdrVariables(const HDRDisplay& a_hdr, bool a_enableHDR, std::string_view a_writer)
	{
		namespace Vars = RenderGraph::Frame::Vars;
		Vars::Set(Vars::HdrEnabled(), a_enableHDR, a_writer);
		FrameGen::PresentationRevision::SetHdr(a_enableHDR, a_writer);
		Vars::TargetIdentity target;
		if (auto* texture = a_hdr.PostChainTarget()) {
			D3D11_TEXTURE2D_DESC desc{};
			texture->GetDesc(&desc);
			target = { reinterpret_cast<std::uint64_t>(texture), { desc.Width, desc.Height }, static_cast<std::uint32_t>(desc.Format) };
		}
		Vars::Set(Vars::HdrOutputTarget(), target, a_writer);
	}
}

void HDRDisplay::PostPostLoad()
{
	// When Upscaling is loaded it installs equivalent hooks for these same addresses in its own
	// PostPostLoad. Only install here when Upscaling is absent.
	if (!globals::features::upscaling.loaded) {
		logger::info("[HDR Display] Installing HDR pipeline hooks (Upscaling not loaded)");
		stl::detour_thunk<HDR_MenuManagerDrawInterfaceStartHook>(REL::RelocationID(79947, 82084));
		NativeHooks::ReplacedBy<HDR_MenuManagerDrawInterfaceStartHook>("the interface point (Scaleform::ReplaySnapshotUi)");
		// The same call site as Upscaling::PostPostLoad's. Its offset differs on GOG and 1.7.99; a thunk written at another
		// runtime's offset patches the wrong instruction, and the game dies on a worker thread during load with no Community
		// Shaders frame on the stack.
		stl::write_thunk_call<HDR_Main_UpdateJitter>(Util::VersionedRelocation::RendererBeginJitterCall());
		NativeHooks::Reached<HDR_Main_UpdateJitter>();
		if (!RenderGraph::Engine::GraphMode())
			stl::write_thunk_call<HDR_Main_PostProcessing>(REL::RelocationID(100430, 107148).address() + REL::Relocate(0x1F0, 0x1E7));
	}

	stl::detour_thunk<HDR_Movie_Draw>(REL::RelocationID(87907, 90279));
	// Graph modes: the engine target set declares the LDR targets in the HDR format from the start, and the upgrade and restore
	// do nothing there.
	for (auto targetId : kLDRTargets)
		RenderGraph::Engine::Targets::PlanTarget(targetId, { .owner = "HDR Display", .format = DXGI_FORMAT_R16G16B16A16_FLOAT });
}

void HDRDisplay::SetupResources()
{
	if (hdrTexture || outputTexture || uiTexture || hdrDataCB) {
		if (!DXVKInterop::GetSingleton()->DrainCommandRing()) {
			logger::error("[HDR] resource rebuild deferred because command completion could not be proven");
			return;
		}
		DestroyResources();
	}

	DetectHDR();

	if (pendingAutoDetect) {
		pendingAutoDetect = false;
		std::lock_guard<std::mutex> lock(settingsMutex);
		settings.enableHDR = isHDRMonitor;
		settings.hdrAutoDetected = true;
		logger::info("[HDR] Auto-configured HDR based on display: {}", isHDRMonitor ? "enabled" : "disabled");
	}
	// The setting reaches the frame as the HdrEnabled variable, written below and at every BeginRenderFrame.
	bool enableHDR;
	{
		std::lock_guard<std::mutex> lock(settingsMutex);
		enableHDR = settings.enableHDR;
	}
	// The frame renders for the HDR state of the revision it adopted. A change of the setting reaches it with a later revision.
	hdrEnabledForFrame = RenderGraph::Frame::Vars::Adopted(RenderGraph::Frame::Vars::HdrEnabled());
	RaiseHdrVariables(*this, enableHDR, "HDRDisplay::SetupResources");

	cachedDisplayMaxLuminance = GetDisplayMaxLuminance();

	// Set up swap chain color space BEFORE querying format and creating textures
	// This ensures outputTexture matches the actual swap chain format for CopyResource
	UpdateSwapChainColorSpace();

	auto renderer = CS_ENGINE_READ(Renderer, Other, globals::game::renderer);
	auto& main = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN];

	D3D11_TEXTURE2D_DESC texDesc{};
	D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
	D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = {};

	REX::W32::AsReal(main.texture)->GetDesc(&texDesc);
	REX::W32::AsReal(main.SRV)->GetDesc(&srvDesc);
	REX::W32::AsReal(main.UAV)->GetDesc(&uavDesc);

	// Get the actual swap chain format for output texture
	DXGI_FORMAT swapChainFormat = DXGI_FORMAT_R10G10B10A2_UNORM;  // HDR format
	DXGI_SWAP_CHAIN_DESC scDesc;
	if (SUCCEEDED(globals::d3d::swapChain->GetDesc(&scDesc))) {
		swapChainFormat = scDesc.BufferDesc.Format;
		logger::info("[HDR] Swap chain format: {} ({})", (int)swapChainFormat,
			swapChainFormat == DXGI_FORMAT_R10G10B10A2_UNORM  ? "R10G10B10A2_UNORM (HDR10)" :
			swapChainFormat == DXGI_FORMAT_R16G16B16A16_FLOAT ? "R16G16B16A16_FLOAT (scRGB)" :
			swapChainFormat == DXGI_FORMAT_R8G8B8A8_UNORM     ? "R8G8B8A8_UNORM (SDR 8-bit)" :
			swapChainFormat == DXGI_FORMAT_B8G8R8A8_UNORM     ? "B8G8R8A8_UNORM (SDR 8-bit)" :
																"other");
	}

	texDesc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
	srvDesc.Format = texDesc.Format;
	uavDesc.Format = texDesc.Format;

	// In graph mode HDR's textures are graph-owned, exported to D3D11 (ORGHDRDisplay::MakeTexture); else D3D11's.
	auto& graphTextures = ORGHDRDisplay::Get();
	hdrTexture = graphTextures.MakeTexture(ORGHDRDisplay::Texture::Scene, texDesc, "HDR::HdrTexture");
	if (!hdrTexture)
		hdrTexture = new Texture2D(texDesc, "HDR::HdrTexture");
	hdrTexture->CreateSRV(srvDesc);
	hdrTexture->CreateUAV(uavDesc);

	// RTV so ISHDR can render directly into this float texture
	D3D11_RENDER_TARGET_VIEW_DESC hdrRtvDesc{};
	hdrRtvDesc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
	hdrRtvDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
	hdrRtvDesc.Texture2D.MipSlice = 0;
	hdrTexture->CreateRTV(hdrRtvDesc);

	// Output texture must match the swap chain format: ApplyHDR does
	// CopyResource(backBuffer, outputTexture) and CopyResource requires identical formats.
	texDesc.Format = swapChainFormat;
	srvDesc.Format = texDesc.Format;
	uavDesc.Format = texDesc.Format;

	outputTexture = graphTextures.MakeTexture(ORGHDRDisplay::Texture::Output, texDesc, "HDR::OutputTexture");
	if (!outputTexture)
		outputTexture = new Texture2D(texDesc, "HDR::OutputTexture");
	outputTexture->CreateSRV(srvDesc);
	outputTexture->CreateUAV(uavDesc);

	// UI texture for separate UI rendering
	// Use R8G8B8A8_UNORM (8-bit SDR) - vanilla UI is SDR and 8-bit precision
	// naturally truncates near-black ghost bar artifacts to zero
	D3D11_TEXTURE2D_DESC uiTexDesc = texDesc;
	uiTexDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	uiTexDesc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

	D3D11_SHADER_RESOURCE_VIEW_DESC uiSrvDesc = srvDesc;
	uiSrvDesc.Format = uiTexDesc.Format;

	D3D11_UNORDERED_ACCESS_VIEW_DESC uiUavDesc = uavDesc;
	uiUavDesc.Format = uiTexDesc.Format;

	uiTexture = graphTextures.MakeTexture(ORGHDRDisplay::Texture::Ui, uiTexDesc, "HDR::UiTexture");
	if (!uiTexture)
		uiTexture = new Texture2D(uiTexDesc, "HDR::UiTexture");
	uiTexture->CreateSRV(uiSrvDesc);
	uiTexture->CreateUAV(uiUavDesc);
	// A new texture's contents are undefined (a graph twin's natively): the first redirect clears it.
	uiTextureClean = false;

	D3D11_RENDER_TARGET_VIEW_DESC rtvDesc{};
	rtvDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	rtvDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
	rtvDesc.Texture2D.MipSlice = 0;
	uiTexture->CreateRTV(rtvDesc);

	hdrDataCB = new ConstantBuffer(ConstantBufferDesc<HDRDataCB>(), "HDR::DataCB");

	UpdateHDRData();

	// In graph mode the graph composes. D3D11 side paths (clean captures) compile the shader when they first need it.
	if (!RenderGraph::Engine::GraphMode())
		GetHDROutputCS();
	// In graph mode ApplyHDR composes on the render graph from here on. A failure is fatal.
	ORGHDRDisplay::Get().Setup();

	UpgradeLDRRenderTargets();
}

void HDRDisplay::BeginRenderFrame()
{
	FrameGen::ActivePresenter().BeginFrame();

	bool requestedHDR;
	{
		std::lock_guard<std::mutex> lock(settingsMutex);
		requestedHDR = settings.enableHDR;
	}
	// The frame renders for the HDR state of the revision it adopted. Native asked for its swap chain at the adoption, and DXVK's
	// swap chain takes the colour space here, in the frame that adopted it. So no frame presents into the other colour space.
	if (const bool adopted = RenderGraph::Frame::Vars::Adopted(RenderGraph::Frame::Vars::HdrEnabled()); adopted != hdrEnabledForFrame) {
		hdrEnabledForFrame = adopted;
		logger::info("HDR: enableHDR={} adopted with the frame revision (the setting is {})", hdrEnabledForFrame, requestedHDR);
		UpdateHDRData();
		UpdateSwapChainColorSpace();
	}
	FollowGraphTextures();
	RaiseHdrVariables(*this, requestedHDR, "HDRDisplay::BeginRenderFrame");
}

namespace
{
	/** @brief A wrapper of a_texture (its reference taken) with a_old's views made again on it. Deletes a_old. */
	Texture2D* Rewrap(Texture2D* a_old, ID3D11Texture2D* a_texture, const char* a_name)
	{
		auto* next = new Texture2D(a_texture, a_name);
		if (a_old->srv) {
			D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
			a_old->srv->GetDesc(&desc);
			next->CreateSRV(desc);
		}
		if (a_old->uav) {
			D3D11_UNORDERED_ACCESS_VIEW_DESC desc{};
			a_old->uav->GetDesc(&desc);
			next->CreateUAV(desc);
		}
		if (a_old->rtv) {
			D3D11_RENDER_TARGET_VIEW_DESC desc{};
			a_old->rtv->GetDesc(&desc);
			next->CreateRTV(desc);
		}
		delete a_old;
		return next;
	}
}

void HDRDisplay::FollowGraphTextures()
{
	// After the frame's adoption point: a new display size is a new version of each graph texture, with a new D3D11 export.
	auto& graph = ORGHDRDisplay::Get();
	const std::pair<ORGHDRDisplay::Texture, Texture2D**> textures[] = {
		{ ORGHDRDisplay::Texture::Scene, &hdrTexture },
		{ ORGHDRDisplay::Texture::Output, &outputTexture },
		{ ORGHDRDisplay::Texture::Ui, &uiTexture },
	};
	static constexpr const char* kNames[] = { "HDR::HdrTexture", "HDR::OutputTexture", "HDR::UiTexture" };
	for (std::size_t i = 0; i < std::size(textures); ++i) {
		auto& wrapper = *textures[i].second;
		if (!wrapper)
			continue;
		auto* next = graph.NewExport(textures[i].first, wrapper->resource.get());
		if (!next)
			continue;
		wrapper = Rewrap(wrapper, next, kNames[i]);
		// A new version's contents are undefined: the next redirect clears it.
		if (textures[i].first == ORGHDRDisplay::Texture::Ui)
			uiTextureClean = false;
	}
}

void HDRDisplay::RedirectFramebuffer()
{
	// Graph modes: the engine's fields hold the engine target set's handles. The post chain writes the HDR target by
	// Vars::HdrOutputTarget, and the UI targets come from Engine::UiTargets.
	if (RenderGraph::Engine::GraphMode())
		return;
	if (!IsHDREnabledForFrame() || !hdrTexture || !hdrTexture->rtv)
		return;

	if (!GetHDROutputCS())
		return;

	if (framebufferRedirected)
		return;

	auto& fb = CS_ENGINE_READ(Renderer, RecordTime, globals::game::renderer)->GetRuntimeData().renderTargets[RE::RENDER_TARGET::kFRAMEBUFFER];

	savedFramebufferTexture = REX::W32::AsReal(fb.texture);
	savedFramebufferSRV = REX::W32::AsReal(fb.SRV);
	savedFramebufferRTV = REX::W32::AsReal(fb.RTV);

	// Redirect to hdrTexture (R16G16B16A16_FLOAT) so ISHDR can write values >1.0
	fb.texture = REX::W32::CastTo<REX::W32::ID3D11Texture2D>(hdrTexture->resource.get());
	fb.SRV = REX::W32::AsW32(hdrTexture->srv.get());
	fb.RTV = REX::W32::AsW32(hdrTexture->rtv.get());

	framebufferRedirected = true;
}

ID3D11Texture2D* HDRDisplay::PostChainTarget() const
{
	// In graph mode the graph's program composes, so the D3D11 shader is not needed.
	if (!loaded || !IsHDREnabledForFrame() || !hdrTexture || !hdrTexture->rtv || !(hdrOutputCS || RenderGraph::Engine::GraphMode()))
		return nullptr;
	return reinterpret_cast<ID3D11Texture2D*>(hdrTexture->resource.get());
}

void HDRDisplay::RestoreFramebuffer()
{
	if (!framebufferRedirected)
		return;

	auto& fb = CS_ENGINE_READ(Renderer, Other, globals::game::renderer)->GetRuntimeData().renderTargets[RE::RENDER_TARGET::kFRAMEBUFFER];

	fb.texture = REX::W32::AsW32(savedFramebufferTexture);
	fb.SRV = REX::W32::AsW32(savedFramebufferSRV);
	fb.RTV = REX::W32::AsW32(savedFramebufferRTV);

	savedFramebufferTexture = nullptr;
	savedFramebufferSRV = nullptr;
	savedFramebufferRTV = nullptr;
	framebufferRedirected = false;
}


void HDRDisplay::SetUIBuffer()
{
	// Graph modes: Scaleform, Bink and ImGui draw into Engine::UiTargets' UI target; kFRAMEBUFFER's field is not swapped.
	if (RenderGraph::Engine::GraphMode())
		return;
	auto& fb = CS_ENGINE_READ(Renderer, RecordTime, globals::game::renderer)->GetRuntimeData().renderTargets[RE::RENDER_TARGET::kFRAMEBUFFER];

	// SDR mode composites UI directly into kFRAMEBUFFER.
	if (!IsHDREnabledForFrame())
		return;

	// Don't redirect if the HDR compute shader isn't available - vanilla UI path works without it
	if (!GetHDROutputCS())
		return;

	if (!uiTexture || !uiTexture->rtv || !hdrDataCB || !outputTexture)
		return;

	if (!savedFramebufferRTV) {
		savedFramebufferRTV = REX::W32::AsReal(fb.RTV);
	}

	// Still clean from the last clear (natively the graph's, after the composite): nothing to clear. A second redirect in a frame
	// clears what the first drew, as before.
	if (!uiTextureClean) {
		float clearColor[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
		globals::profiler->BeginPass("HDRDisplay::ClearUI");
		globals::d3d::context->ClearRenderTargetView(uiTexture->rtv.get(), clearColor);
		globals::profiler->EndPass();
	}
	uiTextureClean = false;

	fb.RTV = REX::W32::AsW32(uiTexture->rtv.get());
	globals::d3d::context->OMSetRenderTargets(1, REX::W32::AsReal(&fb.RTV), nullptr);
}

void HDRDisplay::PrepareMovieDraw()
{
	if (IsHDREnabledForFrame() && !framebufferRedirected && hdrTexture && hdrTexture->rtv) {
		// On the graph the clear is a pass before the composite (ORGHDRDisplay::Compose): the movie draws into the UI texture, and
		// nothing reads or writes the scene until the composite.
		if (ORGHDRDisplay::Get().CanClearScene()) {
			sceneClearFrame = globals::state->frameCount;
		} else {
			const float clearColor[4]{};
			globals::d3d::context->ClearRenderTargetView(hdrTexture->rtv.get(), clearColor);
		}
		movieDrawnFrame = globals::state->frameCount;
		SetUIBuffer();
	}
}

bool HDRDisplay::UsesDeferredPresentComposite() const
{
	return loaded && IsHDREnabledForFrame() &&
	       uiTexture && uiTexture->rtv && (hdrOutputCS || RenderGraph::Engine::GraphMode());
}

void HDRDisplay::SyncFramebufferUIRedirect()
{
	if (RenderGraph::Engine::GraphMode())
		return;
	if (!uiTexture || !uiTexture->rtv)
		return;

	auto& fb = CS_ENGINE_READ(Renderer, RecordTime, globals::game::renderer)->GetRuntimeData().renderTargets[RE::RENDER_TARGET::kFRAMEBUFFER];
	if (!savedFramebufferRTV && REX::W32::AsReal(fb.RTV) != uiTexture->rtv.get())
		savedFramebufferRTV = REX::W32::AsReal(fb.RTV);
	// Engine draws go into it from here.
	uiTextureClean = false;
	fb.RTV = REX::W32::AsW32(uiTexture->rtv.get());
	globals::d3d::context->OMSetRenderTargets(1, REX::W32::AsReal(&fb.RTV), nullptr);
}

namespace
{
	struct PresentSuppressionScope
	{
		PresentSuppressionScope() { globals::features::hdrDisplay.SetPresentSuppressed(true); }
		~PresentSuppressionScope() { globals::features::hdrDisplay.SetPresentSuppressed(false); }
	};

	struct DeferredPresentCleanupScope
	{
		HDRDisplay& hdr;
		~DeferredPresentCleanupScope() { hdr.ClearUIBuffer(); }
	};

	struct SwapChainPresentBottom
	{
		static HRESULT WINAPI thunk(IDXGISwapChain* This, UINT SyncInterval, UINT Flags)
		{
			if (globals::features::hdrDisplay.IsPresentSuppressed())
				return S_OK;

			globals::features::screenshotFeature.ProcessCaptureRequest();

			return TimedPresent(This, SyncInterval, Flags);
		}

		/** @brief Calls the real Present and folds its CPU wait into State::smoothPresentTimeMs. */
		static HRESULT TimedPresent(IDXGISwapChain* swapChain, UINT syncInterval, UINT flags)
		{
			LARGE_INTEGER frequency, presentStart, presentEnd;
			QueryPerformanceFrequency(&frequency);
			QueryPerformanceCounter(&presentStart);
			HRESULT presentResult;
			if (RenderGraph::Engine::Native::PluginPresents::PassesHooks()) {
				// Other plugins' hooks run on the game thread, so this present goes past them.
				RenderGraph::Engine::Native::PluginPresents::NotePresent();
				presentResult = RenderGraph::Engine::Native::Present(syncInterval, flags);
			} else {
				// In native mode, a plugin's Present hook may also draw from its PostDisplay hooks, which run on the main thread.
				const auto serial = RenderGraph::Engine::Tripwire::ForeignDraws::SerializeForeignHook(reinterpret_cast<const void*>(func.address()));
				presentResult = func(swapChain, syncInterval, flags);
			}
			QueryPerformanceCounter(&presentEnd);
			const float presentMs = static_cast<float>(static_cast<double>(presentEnd.QuadPart - presentStart.QuadPart) * 1000.0 / static_cast<double>(frequency.QuadPart));
			auto& smoothPresentTimeMs = globals::state->smoothPresentTimeMs;
			smoothPresentTimeMs = smoothPresentTimeMs * 0.95f + presentMs * 0.05f;
			return presentResult;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	// Vtable slot 35 — patches alpha blend to [One, InvSrcAlpha, Add] when UI is composited from a
	// separate buffer. Mods using [InvSrcAlpha, Zero] (e.g. IED) write alpha*(1-alpha) instead
	// of alpha, causing ~94% scene bleed through opaque windows in the HDROutputCS composite.
	// Only states set while the UI target is bound are patched, so other passes keep the alpha they write.
	struct ID3D11DeviceContext_OMSetBlendState
	{
		static void WINAPI thunk(ID3D11DeviceContext* This, ID3D11BlendState* pBlendState, const FLOAT BlendFactor[4], UINT SampleMask)
		{
			// Another plugin's bind keeps its own state and is judged as that plugin's (ForeignDraws).
			const auto caller = _ReturnAddress();
			const RenderGraph::Engine::Tripwire::ForeignDraws::OuterCaller outer(caller);
			if (RenderGraph::Engine::Tripwire::ForeignDraws::IsForeign(caller))
				return func(This, pBlendState, BlendFactor, SampleMask);
			if (pBlendState) {
				auto& hdr = globals::features::hdrDisplay;
				const bool separateUICapture = hdr.loaded && hdr.uiTexture && hdr.IsHDREnabledForFrame();
				if (separateUICapture) {
					auto* patched = hdr.GetPatchedAlphaBlendState(pBlendState);
					if (patched != pBlendState && hdr.IsUICoverageTargetBound())
						pBlendState = patched;
				}
			}
			func(This, pBlendState, BlendFactor, SampleMask);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
}

void HDRDisplay::InstallSwapChainPresentHooks(IDXGISwapChain* swapChain, std::uintptr_t originalPresent)
{
	stl::detour_vfunc<8, SwapChainPresentBottom>(swapChain, originalPresent);
	stl::detour_vfunc<35, ID3D11DeviceContext_OMSetBlendState>(globals::d3d::context);
}

HRESULT WINAPI HDRDisplay::PresentBelowHooks(IDXGISwapChain* swapChain, UINT syncInterval, UINT flags)
{
	return SwapChainPresentBottom::func(swapChain, syncInterval, flags);
}

bool HDRDisplay::IsUICoverageTargetBound() const
{
	winrt::com_ptr<ID3D11RenderTargetView> bound;
	globals::d3d::context->OMGetRenderTargets(1, bound.put(), nullptr);
	return bound && uiTexture && bound.get() == uiTexture->rtv.get();
}

ID3D11BlendState* HDRDisplay::GetPatchedAlphaBlendState(ID3D11BlendState* original)
{
	auto it = patchedBlendStateCache.find(original);
	if (it != patchedBlendStateCache.end())
		return it->second.patched ? it->second.patched.get() : original;

	auto& entry = patchedBlendStateCache[original];
	entry.original.copy_from(original);

	D3D11_BLEND_DESC desc{};
	original->GetDesc(&desc);

	const int slotCount = desc.IndependentBlendEnable ? 8 : 1;
	bool needsPatch = false;
	for (int i = 0; i < slotCount; i++) {
		const auto& rt = desc.RenderTarget[i];
		if (rt.BlendEnable &&
			(rt.SrcBlendAlpha != D3D11_BLEND_ONE ||
				rt.DestBlendAlpha != D3D11_BLEND_INV_SRC_ALPHA ||
				rt.BlendOpAlpha != D3D11_BLEND_OP_ADD)) {
			needsPatch = true;
			break;
		}
	}

	if (!needsPatch) {
		return original;
	}

	for (int i = 0; i < slotCount; i++) {
		auto& rt = desc.RenderTarget[i];
		if (rt.BlendEnable) {
			rt.SrcBlendAlpha = D3D11_BLEND_ONE;
			rt.DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
			rt.BlendOpAlpha = D3D11_BLEND_OP_ADD;
		}
	}
	if (!desc.IndependentBlendEnable) {
		for (int i = 1; i < 8; i++)
			desc.RenderTarget[i] = desc.RenderTarget[0];
	}

	winrt::com_ptr<ID3D11BlendState> patched;
	if (FAILED(globals::d3d::device->CreateBlendState(&desc, patched.put()))) {
		return original;
	}

	auto* raw = patched.get();
	entry.patched = std::move(patched);
	return raw;
}

HRESULT HDRDisplay::PresentToSwapChain(IDXGISwapChain* swapChain, UINT syncInterval, UINT flags)
{
	globals::features::screenshotFeature.ProcessCaptureRequest();
	return SwapChainPresentBottom::TimedPresent(swapChain, syncInterval, flags);
}

void HDRDisplay::DrawImGuiForPresent()
{
	if (UsesDeferredPresentComposite() && uiTexture && uiTexture->rtv && uiTexture->resource) {
		ID3D11RenderTargetView* uiRTV = uiTexture->rtv.get();
		D3D11_TEXTURE2D_DESC texDesc{};
		uiTexture->resource->GetDesc(&texDesc);

		if (texDesc.Width > 0) {
			globals::d3d::context->OMSetRenderTargets(1, &uiRTV, nullptr);

			D3D11_VIEWPORT uiViewport{};
			uiViewport.Width = static_cast<float>(texDesc.Width);
			uiViewport.Height = static_cast<float>(texDesc.Height);
			uiViewport.MinDepth = 0.0f;
			uiViewport.MaxDepth = 1.0f;
			globals::d3d::context->RSSetViewports(1, &uiViewport);
		}
	} else {
		auto& data = CS_ENGINE_READ(Renderer, Other, globals::game::renderer)->GetRuntimeData().renderTargets[RE::RENDER_TARGET::kFRAMEBUFFER];
		{
			auto* rtv = RenderGraph::Engine::Tripwire::Unwrap(data.RTV);  // the field holds a handle in graph modes
			globals::d3d::context->OMSetRenderTargets(1, &rtv, nullptr);
		}
	}
}

void HDRDisplay::RunHDRBeforePresentChain(bool hdrReady)
{
	if (!hdrReady)
		return;

	ID3D11RenderTargetView* nullRTV = nullptr;
	globals::d3d::context->OMSetRenderTargets(1, &nullRTV, nullptr);
	ApplyHDR();
}

HRESULT HDRDisplay::RunPresentChainWithHDR(
	IDXGISwapChain* swapChain,
	UINT syncInterval,
	UINT flags,
	bool hdrReady,
	const std::function<HRESULT(IDXGISwapChain*, UINT, UINT)>& presentChain,
	const std::function<HRESULT(IDXGISwapChain*, UINT, UINT, const std::function<HRESULT(IDXGISwapChain*, UINT, UINT)>&)>& frameEnd)
{
	if (UsesDeferredPresentComposite()) {
		DeferredPresentCleanupScope cleanup{ *this };
		SyncFramebufferUIRedirect();
		{
			PresentSuppressionScope suppress;
			const HRESULT suppressedResult = presentChain(swapChain, syncInterval, flags);
			if (suppressedResult != S_OK) {
				logger::warn("Suppressed presentChain returned {:08X} (expected S_OK)", static_cast<unsigned>(suppressedResult));
				return suppressedResult;
			}
		}

		ID3D11RenderTargetView* nullRTV = nullptr;
		globals::d3d::context->OMSetRenderTargets(1, &nullRTV, nullptr);
		ApplyHDR();
		// The suppressed chain left the frame's end to this present, so HDR output is a step of the UI stage.
		return frameEnd(swapChain, syncInterval, flags, [this](IDXGISwapChain* a_swapChain, UINT a_syncInterval, UINT a_flags) {
			return PresentToSwapChain(a_swapChain, a_syncInterval, a_flags);
		});
	}

	RunHDRBeforePresentChain(hdrReady);

	if (hdrReady) {
		ClearUIBuffer();
		auto& data = CS_ENGINE_READ(Renderer, RecordTime, globals::game::renderer)->GetRuntimeData().renderTargets[RE::RENDER_TARGET::kFRAMEBUFFER];
		{
			auto* rtv = RenderGraph::Engine::Tripwire::Unwrap(data.RTV);  // the field holds a handle in graph modes
			globals::d3d::context->OMSetRenderTargets(1, &rtv, nullptr);
		}
	}

	return presentChain(swapChain, syncInterval, flags);
}

HRESULT HDRDisplay::HandleSwapChainPresent(
	IDXGISwapChain* swapChain,
	UINT syncInterval,
	UINT flags,
	const std::function<HRESULT(IDXGISwapChain*, UINT, UINT)>& presentChain,
	const std::function<HRESULT(IDXGISwapChain*, UINT, UINT, const std::function<HRESULT(IDXGISwapChain*, UINT, UINT)>&)>& frameEnd)
{
	const bool hdrReady = loaded && hdrDataCB && outputTexture && IsHDREnabledForFrame();
	D3D11_VIEWPORT savedViewport{};
	UINT viewportCount = 1;
	globals::d3d::context->RSGetViewports(&viewportCount, &savedViewport);

	// Minimized or being resized: no HDR or UI composite this frame (upscaling is suspended too). An unfocused window still composes:
	// it can be seen on another monitor, and with HDR on only the composite writes the back buffer.
	if (Upscaling::IsUpscalerSuspended()) {
		ClearUIBuffer();
		{
			ZoneScopedN("CS.Present.Overlay");
			auto& framebuffer = CS_ENGINE_READ(Renderer, Other, globals::game::renderer)->GetRuntimeData().renderTargets[RE::RENDER_TARGET::kFRAMEBUFFER];
			auto* rtv = RenderGraph::Engine::Tripwire::Unwrap(framebuffer.RTV);
			globals::d3d::context->OMSetRenderTargets(1, &rtv, nullptr);
			globals::menu->DrawOverlay();
		}
		globals::d3d::context->RSSetViewports(1, &savedViewport);
		return presentChain(swapChain, syncInterval, flags);
	}

	{
		ZoneScopedN("CS.Present.ImGuiTarget");
		DrawImGuiForPresent();
	}
	{
		ZoneScopedN("CS.Present.Overlay");
		globals::menu->DrawOverlay();
	}
	globals::d3d::context->RSSetViewports(1, &savedViewport);

	ZoneScopedN("CS.Present.HdrChain");
	return RunPresentChainWithHDR(swapChain, syncInterval, flags, hdrReady, presentChain, frameEnd);
}

void HDRDisplay::ClearUIBuffer()
{
	auto* context = globals::d3d::context;
	// The graph cleared it after this frame's composite (ORGHDRDisplay).
	if (context && uiTexture && uiTexture->rtv) {
		if (!ORGHDRDisplay::Get().TakeUIClear()) {
			float clearColor[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
			globals::profiler->BeginPass("HDRDisplay::ClearUI");
			context->ClearRenderTargetView(uiTexture->rtv.get(), clearColor);
			globals::profiler->EndPass();
		}
		uiTextureClean = true;
	}

	if (savedFramebufferRTV) {
		auto& data = CS_ENGINE_READ(Renderer, Other, globals::game::renderer)->GetRuntimeData().renderTargets[RE::RENDER_TARGET::kFRAMEBUFFER];
		data.RTV = REX::W32::AsW32(savedFramebufferRTV);
		savedFramebufferRTV = nullptr;
		if (context) {
			auto* rtv = RenderGraph::Engine::Tripwire::Unwrap(data.RTV);
			context->OMSetRenderTargets(1, &rtv, nullptr);
		}
	}
}

void HDRDisplay::ApplyHDR()
{
	ZoneScoped;
	CS_GPU_ZONE(globals::state->tracyCtx, "HDR Processing");

	std::lock_guard<std::mutex> lock(settingsMutex);

	if (!hdrDataCB || !hdrTexture || !outputTexture)
		return;

	auto context = globals::d3d::context;
	auto state = globals::state;
	auto renderer = CS_ENGINE_READ(Renderer, RecordTime, globals::game::renderer);

	UpdateHDRData();

	// A movie frame's scene clear the graph was to make before the composite (PrepareMovieDraw); one from an earlier frame whose
	// composite never ran is dropped, since that frame's scene was never read.
	const bool clearScene = std::exchange(sceneClearFrame, UINT32_MAX) == globals::state->frameCount;

	state->BeginPerfEvent("HDR Processing");

	{
		// When HDR is enabled, ISHDR wrote to hdrTexture (float16, values >1.0 preserved).
		// When SDR, ISHDR wrote to kFRAMEBUFFER (UNORM, tonemapped 0-1).
		auto& framebufferRT = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kFRAMEBUFFER];

		// Scene SRV selection:
		// - HDR: hdrTexture has float16 scene values >1.0 preserved from ISHDR.
		// - SDR: kFRAMEBUFFER has the tonemapped 0-1 ISHDR output.
		ID3D11ShaderResourceView* sceneSRV =
			(IsHDREnabledForFrame() && hdrTexture && hdrTexture->srv) ? hdrTexture->srv.get() :
																	RenderGraph::Engine::Tripwire::Unwrap(framebufferRT.SRV);

		ID3D11ShaderResourceView* uiSRV = nullptr;
		if (uiTexture && uiTexture->srv) {
			uiSRV = uiTexture->srv.get();
		}

		// In graph mode the graph composes, so the D3D11 shader is not compiled here.
		if (!RenderGraph::Engine::GraphMode() && !GetHDROutputCS()) {
			// Fallback: HDR shader files not present - copy kFRAMEBUFFER directly to output
			globals::profiler->BeginPass("HDRDisplay::BackBufferCopy");
			// Graph modes: kFRAMEBUFFER is the scene back buffer slot itself, which the present copies into the swap chain.
			if (!RenderGraph::Engine::GraphMode()) {
				ID3D11Texture2D* backBuffer = nullptr;
				HRESULT hr = globals::d3d::swapChain->GetBuffer(0, IID_PPV_ARGS(&backBuffer));
				if (SUCCEEDED(hr) && backBuffer) {
					context->CopyResource(backBuffer, REX::W32::AsReal(framebufferRT.texture));
					backBuffer->Release();
				}
			}
			globals::profiler->EndPass();

			RestoreCleanScene();
			state->EndPerfEvent();
			return;
		}

		winrt::com_ptr<ID3D11Texture2D> backBuffer;
		// Graph modes: the composite writes the scene back buffer slot, which the present copies into the swap chain.
		if (auto* slot = RenderGraph::Engine::GraphMode() ? RenderGraph::Engine::UiTargets::BackBufferTexture() : nullptr)
			backBuffer.copy_from(RenderGraph::Engine::Tripwire::Unwrap(slot));
		else
			globals::d3d::swapChain->GetBuffer(0, IID_PPV_ARGS(backBuffer.put()));

		// In graph mode the composite, and the copy when it can, run on the render graph. Else D3D11.
		// Graph mode composes and copies on the graph, or, while the UI stage lags, nothing runs on D3D11 either.
		// With the menu open the graph also composes the scene alone, which a screenshot copies so it shows no menu.
		if (ORGHDRDisplay::Get().Compose(BuildHDRData(), backBuffer.get(), clearScene, Menu::GetSingleton()->IsOpen()) == ORGHDRDisplay::Composed::None) {
			// The D3D11 composite and copy below read what the UI stage draws, so the stage's work goes first.
			ORGHDRDisplay::Get().FollowWithD3D11();
			// The graph did not compose, so it did not clear the scene either.
			if (clearScene && hdrTexture->rtv) {
				const float clearColor[4]{};
				context->ClearRenderTargetView(hdrTexture->rtv.get(), clearColor);
			}
			DispatchHDROutput(sceneSRV, uiSRV, outputTexture->uav.get());
			if (backBuffer) {
				globals::profiler->BeginPass("HDRDisplay::BackBufferCopy");
				context->CopyResource(backBuffer.get(), outputTexture->resource.get());
				globals::profiler->EndPass();
			}
		}
	}

	RestoreCleanScene();
	state->EndPerfEvent();
}

void HDRDisplay::DispatchHDROutput(ID3D11ShaderResourceView* sceneSRV, ID3D11ShaderResourceView* uiSRV, ID3D11UnorderedAccessView* uav)
{
	auto context = globals::d3d::context;
	auto computeShader = GetHDROutputCS();
	if (!computeShader || !uav)
		return;

	ID3D11ShaderResourceView* views[2] = { sceneSRV, uiSRV };
	context->CSSetShaderResources(0, ARRAYSIZE(views), views);

	ID3D11UnorderedAccessView* uavs[1] = { uav };
	context->CSSetUnorderedAccessViews(0, ARRAYSIZE(uavs), uavs, nullptr);

	ID3D11Buffer* cbs[1] = { hdrDataCB->CB() };
	context->CSSetConstantBuffers(0, ARRAYSIZE(cbs), cbs);

	context->CSSetShader(computeShader, nullptr, 0);

	auto dispatchCount = Util::DisplayDispatchCount();
	globals::profiler->BeginPass("HDRDisplay::HDROutput");
	context->Dispatch(dispatchCount.x, dispatchCount.y, 1);
	globals::profiler->EndPass();

	views[0] = nullptr;
	views[1] = nullptr;
	context->CSSetShaderResources(0, ARRAYSIZE(views), views);

	uavs[0] = nullptr;
	context->CSSetUnorderedAccessViews(0, ARRAYSIZE(uavs), uavs, nullptr);

	cbs[0] = nullptr;
	context->CSSetConstantBuffers(0, ARRAYSIZE(cbs), cbs);

	context->CSSetShader(nullptr, nullptr, 0);
}

void HDRDisplay::SnapshotCleanScene()
{
	if (!hdrTexture || !hdrTexture->resource)
		return;

	const D3D11_TEXTURE2D_DESC& sceneDesc = hdrTexture->desc;

	// (Re)create on first use or when the scene texture changes.
	if (cleanSceneCapture) {
		const D3D11_TEXTURE2D_DESC& capDesc = cleanSceneCapture->desc;
		if (capDesc.Width != sceneDesc.Width || capDesc.Height != sceneDesc.Height || capDesc.Format != sceneDesc.Format) {
			cleanSceneCapture->srv = nullptr;
			cleanSceneCapture->resource = nullptr;
			delete cleanSceneCapture;
			cleanSceneCapture = nullptr;
		}
	}

	if (!cleanSceneCapture) {
		D3D11_TEXTURE2D_DESC capDesc = sceneDesc;
		capDesc.MipLevels = 1;
		capDesc.ArraySize = 1;
		capDesc.SampleDesc.Count = 1;
		capDesc.SampleDesc.Quality = 0;
		capDesc.Usage = D3D11_USAGE_DEFAULT;
		capDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		capDesc.CPUAccessFlags = 0;
		capDesc.MiscFlags = 0;

		cleanSceneCapture = new Texture2D(capDesc, "HDR::CleanSceneCapture");

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = capDesc.Format;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
		srvDesc.Texture2D.MipLevels = 1;
		cleanSceneCapture->CreateSRV(srvDesc);
	}

	globals::profiler->BeginPass("HDRDisplay::CleanSceneSnapshot");
	globals::d3d::context->CopyResource(cleanSceneCapture->resource.get(), hdrTexture->resource.get());
	globals::profiler->EndPass();
	cleanSceneCaptureFrame = globals::state->frameCount;
}

void HDRDisplay::RestoreCleanScene()
{
	if (!IsCleanSceneCaptureFresh() || !hdrTexture || !hdrTexture->resource ||
		!cleanSceneCapture || !cleanSceneCapture->resource)
		return;

	globals::profiler->BeginPass("HDRDisplay::CleanSceneRestore");
	globals::d3d::context->CopyResource(hdrTexture->resource.get(), cleanSceneCapture->resource.get());
	globals::profiler->EndPass();
}

bool HDRDisplay::IsCleanSceneCaptureFresh() const
{
	return cleanSceneCapture && cleanSceneCapture->srv && cleanSceneCaptureFrame == globals::state->frameCount;
}

ID3D11Texture2D* HDRDisplay::ComposeCleanCapture(ID3D11ShaderResourceView* sceneSRV, bool sdrPreview)
{
	std::lock_guard<std::mutex> lock(settingsMutex);

	if (!IsHDREnabledForFrame() || !sceneSRV || !hdrDataCB || !outputTexture || !outputTexture->uav || !outputTexture->resource)
		return nullptr;

	if (!GetHDROutputCS())
		return nullptr;

	// Null UI SRV (t1 samples as 0) leaves the scene alone: no UI, menu, or blur.
	HDRDataCB data = BuildHDRData();
	data.previewSDR = sdrPreview ? 1.f : 0.f;
	hdrDataCB->Update(data);

	DispatchHDROutput(sceneSRV, nullptr, outputTexture->uav.get());

	// Restore the canonical CB for the display composite this frame.
	UpdateHDRData();

	return outputTexture->resource.get();
}

void HDRDisplay::DestroyResources()
{
	if (hdrTexture) {
		hdrTexture->srv = nullptr;
		hdrTexture->uav = nullptr;
		hdrTexture->rtv = nullptr;
		hdrTexture->resource = nullptr;
		delete hdrTexture;
		hdrTexture = nullptr;
	}

	if (outputTexture) {
		outputTexture->srv = nullptr;
		outputTexture->uav = nullptr;
		outputTexture->resource = nullptr;
		delete outputTexture;
		outputTexture = nullptr;
	}

	if (uiTexture) {
		uiTexture->srv = nullptr;
		uiTexture->uav = nullptr;
		uiTexture->rtv = nullptr;
		uiTexture->resource = nullptr;
		delete uiTexture;
		uiTexture = nullptr;
	}

	// The graph-owned ones go once D3D11 is past them, now that nothing of D3D11 views them.
	ORGHDRDisplay::Get().ReleaseTextures();

	if (cleanSceneCapture) {
		cleanSceneCapture->srv = nullptr;
		cleanSceneCapture->resource = nullptr;
		delete cleanSceneCapture;
		cleanSceneCapture = nullptr;
		cleanSceneCaptureFrame = UINT32_MAX;
	}

	if (hdrDataCB) {
		delete hdrDataCB;
		hdrDataCB = nullptr;
	}

	RestoreLDRRenderTargets();
}

void HDRDisplay::UpgradeLDRRenderTargets()
{
	// Graph modes: the targets are declared in the HDR format from the start (the plans in PostPostLoad).
	if (RenderGraph::Engine::GraphMode())
		return;
	auto renderer = CS_ENGINE_READ(Renderer, RecordTime, globals::game::renderer);
	auto device = globals::d3d::device;

	for (auto targetId : kLDRTargets) {
		auto& rt = renderer->GetRuntimeData().renderTargets[targetId];
		if (!rt.texture)
			continue;

		D3D11_TEXTURE2D_DESC origDesc{};
		REX::W32::AsReal(rt.texture)->GetDesc(&origDesc);

		if (origDesc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT)
			continue;

		SavedRenderTarget saved;
		saved.texture = REX::W32::AsReal(rt.texture);
		saved.RTV = REX::W32::AsReal(rt.RTV);
		saved.SRV = REX::W32::AsReal(rt.SRV);
		saved.UAV = REX::W32::AsReal(rt.UAV);

		D3D11_TEXTURE2D_DESC newDesc = origDesc;
		newDesc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;

		ID3D11Texture2D* newTexture = nullptr;
		if (FAILED(device->CreateTexture2D(&newDesc, nullptr, &newTexture)))
			continue;
		Util::SetResourceName(newTexture, "HDR::%s", std::string(magic_enum::enum_name(targetId)).c_str());

		ID3D11RenderTargetView* newRTV = nullptr;
		D3D11_RENDER_TARGET_VIEW_DESC rtvDesc{};
		rtvDesc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
		rtvDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
		rtvDesc.Texture2D.MipSlice = 0;
		if (FAILED(device->CreateRenderTargetView(newTexture, &rtvDesc, &newRTV))) {
			newTexture->Release();
			continue;
		}

		ID3D11ShaderResourceView* newSRV = nullptr;
		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
		srvDesc.Texture2D.MostDetailedMip = 0;
		srvDesc.Texture2D.MipLevels = 1;
		if (FAILED(device->CreateShaderResourceView(newTexture, &srvDesc, &newSRV))) {
			newRTV->Release();
			newTexture->Release();
			continue;
		}

		ID3D11UnorderedAccessView* newUAV = nullptr;
		if (rt.UAV) {
			D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
			REX::W32::AsReal(rt.UAV)->GetDesc(&uavDesc);
			uavDesc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;

			if (FAILED(device->CreateUnorderedAccessView(newTexture, &uavDesc, &newUAV))) {
				newSRV->Release();
				newRTV->Release();
				newTexture->Release();
				continue;
			}
		}

		rt.texture = REX::W32::AsW32(newTexture);
		rt.RTV = REX::W32::AsW32(newRTV);
		rt.SRV = REX::W32::AsW32(newSRV);
		rt.UAV = REX::W32::AsW32(newUAV);

		savedLDRTargets.push_back({ targetId, saved });
		logger::info("[HDR] Upgraded render target {} to R16G16B16A16_FLOAT (was format {})", static_cast<int>(targetId), static_cast<int>(origDesc.Format));
	}
}

void HDRDisplay::RestoreLDRRenderTargets()
{
	auto renderer = CS_ENGINE_READ(Renderer, Other, globals::game::renderer);

	for (auto& [targetId, saved] : savedLDRTargets) {
		auto& rt = renderer->GetRuntimeData().renderTargets[targetId];

		if (rt.texture)
			rt.texture->Release();
		if (rt.RTV)
			rt.RTV->Release();
		if (rt.SRV)
			rt.SRV->Release();
		if (rt.UAV)
			rt.UAV->Release();

		rt.texture = REX::W32::AsW32(saved.texture);
		rt.RTV = REX::W32::AsW32(saved.RTV);
		rt.SRV = REX::W32::AsW32(saved.SRV);
		rt.UAV = REX::W32::AsW32(saved.UAV);
	}
	savedLDRTargets.clear();
}

void HDRDisplay::ClearShaderCache()
{
	patchedBlendStateCache.clear();
	// The graph's HDR output program reloads with every live pipeline (RenderGraphRuntime::RequestShaderReload).
	if (hdrOutputCS) {
		hdrOutputCS->Release();
		hdrOutputCS = nullptr;
	}
}

ID3D11ComputeShader* HDRDisplay::GetHDROutputCS()
{
	if (!hdrOutputCS) {
		std::vector<std::pair<const char*, const char*>> defines;
		hdrOutputCS = static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\HDRDisplay\\HDROutputCS.hlsl", defines, "cs_5_0"));
		if (!hdrOutputCS) {
			logger::error("HDR: Failed to compile HDROutputCS.hlsl");
		}
	}
	return hdrOutputCS;
}

float HDRDisplay::GetDisplayMaxLuminance() const
{
	RefreshDisplayLuminance();
	return cachedDisplayMaxLuminance;
}

void HDRDisplay::RefreshDisplayLuminance() const
{
	// MaxLuminance is only meaningful while the output is in an HDR colour space. On an SDR
	// display it is EDID metadata the panel advertises, which is routinely far above anything it
	// can show -- reporting it unqualified is how a 300 nit SDR monitor gets described as 1500
	// nits. Record whether the query succeeded and whether the output is actually in HDR so the
	// UI can say which of those it is instead of printing a number that looks authoritative.
	cachedDisplayLuminanceValid = false;
	cachedDisplayIsHDR = false;
	static bool s_loggedFailure = false;

	winrt::com_ptr<IDXGIOutput> output;
	if (globals::d3d::swapChain && SUCCEEDED(globals::d3d::swapChain->GetContainingOutput(output.put()))) {
		winrt::com_ptr<IDXGIOutput6> output6;
		if (SUCCEEDED(output->QueryInterface(IID_PPV_ARGS(output6.put())))) {
			DXGI_OUTPUT_DESC1 desc1{};
			if (SUCCEEDED(output6->GetDesc1(&desc1))) {
				cachedDisplayLuminanceValid = true;
				cachedDisplayIsHDR =
					desc1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 ||
					desc1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709;
				cachedDisplayMaxLuminance = desc1.MaxLuminance >= 80.0f ? desc1.MaxLuminance : 1000.0f;
				static bool s_logged = false;
				if (!std::exchange(s_logged, true)) {
					logger::info("[HDR] display luminance: max {:.1f} maxFullFrame {:.1f} min {:.4f} | colorSpace {} | bitsPerColor {} | isHDR {}",
						desc1.MaxLuminance, desc1.MaxFullFrameLuminance, desc1.MinLuminance,
						static_cast<int>(desc1.ColorSpace), desc1.BitsPerColor, cachedDisplayIsHDR);
				}
			}
		}
	}
	if (!cachedDisplayLuminanceValid && !std::exchange(s_loggedFailure, true)) {
		logger::warn("[HDR] display luminance query failed -- falling back to {:.1f} nits (swapChain {}, GetContainingOutput/GetDesc1 unavailable)",
			cachedDisplayMaxLuminance, globals::d3d::swapChain ? "present" : "null");
	}
}

float4 HDRDisplay::GetSharedDataHDR() const
{
	if (!loaded)
		return { 0.0f, 0.0f, 0.0f, 0.0f };

	auto* state = globals::state;
	const bool isMainOrLoading = state->IsMainOrLoadingMenuOpen();
	const auto& snapshot = Snapshot::Current();
	const bool inMenuOrPause = isMainOrLoading || state->isMapMenuOpen || (snapshot && (snapshot->menus.paused || snapshot->menus.main || snapshot->menus.loading));

	float menuSceneEncoding = kHdrMenuSceneGameplay;
	if (isMainOrLoading) {
		menuSceneEncoding = kHdrMenuSceneMainOrLoading;
	} else if (inMenuOrPause) {
		menuSceneEncoding = kHdrMenuScenePauseOrMap;
	}

	return {
		IsHDREnabledForFrame() ? 1.0f : 0.0f,
		static_cast<float>(settings.hdrPaperWhite),
		static_cast<float>(settings.hdrPeakNits),
		menuSceneEncoding
	};
}

HDRDisplay::HDRDataCB HDRDisplay::BuildHDRData() const
{
	bool isMainOrLoadingMenu = globals::state->IsMainOrLoadingMenuOpen() || movieDrawnFrame == globals::state->frameCount;
	// Linear Lighting keeps the pipeline linear throughout.
	// Without it, ISHDR gamma-encodes its output even in HDR mode.
	bool isSceneLinear = globals::features::linearLighting.IsLinearLightingActive() && !isMainOrLoadingMenu && !globals::state->IsFlatWorldMapOpen();

	const bool applyAutoHDR = globals::features::effects11.ReplacedTonemapperThisFrame();
	float effectivePeakNits = static_cast<float>(applyAutoHDR ? std::min(settings.hdrPeakNits, kAutoHDRMaxNits) : settings.hdrPeakNits);

	HDRDataCB data{};
	data.enableHDR = IsHDREnabledForFrame() ? 1.f : 0.f;
	data.paperWhite = static_cast<float>(settings.hdrPaperWhite);
	data.peakNits = effectivePeakNits;
	data.pad0 = 0.0f;
	data.uiBrightness = settings.hdrUIBrightness;
	data.isSceneLinear = isSceneLinear ? 1.f : 0.f;
	data.isMainOrLoadingMenu = isMainOrLoadingMenu ? 1.f : 0.f;
	data.previewSDR = 0.f;
	// Effects11 ENB presets are SDR; Jiaye SDR-only tonemappers opt in via Color Grading AutoHDR.
	data.applyAutoHDR = (applyAutoHDR || globals::features::postProcessing.WantsAutoHDR()) ? 1.f : 0.f;
	return data;
}

void HDRDisplay::UpdateHDRData() const
{
	if (!hdrDataCB)
		return;

	hdrDataCB->Update(BuildHDRData());
}

void HDRDisplay::UpdateSwapChainColorSpace() const
{
	// The output's HDR state can change under us (the user toggling Windows HDR, or the swap
	// chain moving to another monitor), so the cached luminance is read again here.
	RefreshDisplayLuminance();

	FrameGen::ActivePresenter().SetColorSpace(IsHDREnabledForFrame());
}
