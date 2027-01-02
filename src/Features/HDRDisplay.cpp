#include "HDRDisplay.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/Publication.h"

#include "PCH.h"

#include "Effects11.h"
#include "EnginePorts/Targets/EngineTargets.h"
#include "Features/HDRDisplay/HDRDisplayPasses.h"
#include "Globals.h"
#include "I18n/I18n.h"
#include "LinearLighting.h"
#include "Menu.h"
#include "PostProcessing.h"
#include "RenderGraph/Frame/Variables.h"
#include "RenderGraph/Native/Presentation.h"
#include "ShaderCache.h"
#include "State.h"
#include "Upscaling.h"
#include "Util.h"
#include "Utils/VersionedRelocation.h"
#include "Utils/Wine.h"
#include <algorithm>
#include <dxgi1_4.h>
#include <dxgi1_6.h>
#include <imgui.h>
#include <optional>
#include <winrt/base.h>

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

	// Of the output the swap chain's window is on.
	std::optional<DXGI_COLOR_SPACE_TYPE> OutputColorSpace(IDXGISwapChain* swapChain)
	{
		winrt::com_ptr<IDXGIOutput> output;
		if (FAILED(swapChain->GetContainingOutput(output.put())))
			return std::nullopt;
		DXGI_OUTPUT_DESC1 desc{};
		const auto output6 = output.try_as<IDXGIOutput6>();
		if (!output6 || FAILED(output6->GetDesc1(&desc)))
			return std::nullopt;
		return desc.ColorSpace;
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
			// Windows names no display for the output. DXGI still tells whether HDR is on there, but not whether the display could.
			const auto colorSpace = OutputColorSpace(swapChain);
			if (!colorSpace) {
				logger::warn("[HDR] HDR detection failed - cannot determine the window's output");
				return false;
			}
			supported = enabled = *colorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
			logger::debug("[HDR] DXGI fallback detection: colorSpace={}", static_cast<int>(*colorSpace));
			return true;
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

			const auto swapChainOutputColorSpace = OutputColorSpace(swapChain).value_or(DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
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

	// Upscaling's hook on the same address does this when it is loaded.
	struct HDR_Main_UpdateJitter
	{
		static void thunk(RE::BSGraphics::State* a_state)
		{
			globals::features::hdrDisplay.BeginRenderFrame();
			func(a_state);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
}

bool HDRDisplay::isHDRMonitor = false;
bool HDRDisplay::isHDRCapableMonitor = false;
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
	const auto hdr10 = RenderGraph::Engine::Native::Presentation::Get().OutputTakesHdr10();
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
	logger::info(
		"[HDR] Wine {} on {}: display server {}, WINE_GRAPHICS_DRIVER wayland {}, Wayland session {} ({}), gamescope {}, snap {}, "
		"swap chain HDR10 {}",
		wine.version, wine.host, display, wine.waylandRequested, wine.waylandSession, wine.waylandSocket.empty() ? "-" : wine.waylandSocket,
		wine.gamescope, wine.snap, hdr10 ? (*hdr10 ? "yes" : "no") : "unknown");
	logger::info("[HDR] {}", HostHdrMessage());
}

std::string HDRDisplay::HostHdrMessage()
{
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
		if (settings.enableHDR && startedWithHdr == false) {
			ImGui::Spacing();
			Util::Text::WrappedInfo("%s", T(TKEY("restart_for_precision"), "HDR was off when the game started. Restart the game for smoother gradients."));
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
			ImGui::CloseCurrentPopup();
		}
		ImGui::SameLine();
		if (Util::Button(cancelLabel, ImVec2(buttonWidth, 0))) {
			{
				std::lock_guard<std::mutex> lock(settingsMutex);
				settings.enableHDR = false;
			}
			showHDRWarningPopup = false;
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

		uint currentPaperWhite;
		uint currentPeakNits;
		{
			std::lock_guard<std::mutex> lock(settingsMutex);
			currentPaperWhite = settings.hdrPaperWhite;
			currentPeakNits = settings.hdrPeakNits;
		}

		ImGui::SliderInt(T(TKEY("paper_white_nits"), "Paper White (nits)"), reinterpret_cast<int*>(&currentPaperWhite), 80, 500);
		{
			std::lock_guard<std::mutex> lock(settingsMutex);
			if (currentPaperWhite >= settings.hdrPeakNits) {
				currentPaperWhite = settings.hdrPeakNits - 1;
			}
			settings.hdrPaperWhite = currentPaperWhite;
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

	// Defer auto-detection to PreCreateRenderTargets where the swap chain is available.
	// hdrAutoDetected starts false in defaults and is only set true after auto-detect
	// completes, so this correctly triggers on first launch even
	// when the default config was auto-generated with enableHDR: false.
	if (!settings.hdrAutoDetected) {
		pendingAutoDetect = true;
		logger::info("[HDR] Auto-detection not yet run - deferring until the swap chain exists");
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
	// Prefs ini is read after plugin load and may clear this. It follows HDR's setting, since a 64-bit main target costs GPU time.
	auto setting = CS_ENGINE_READ(Ini, RE::GetINISetting("bUse64bitsHDRRenderTarget:Display"));
	if (setting) {
		bool enableHDR = false;
		{
			std::lock_guard lock(settingsMutex);
			// A first start follows the display.
			if (std::exchange(pendingAutoDetect, false)) {
				bool supported = false, enabled = false;
				if (globals::d3d::swapChain)
					IsHDRSupportedAndEnabled(globals::d3d::swapChain, supported, enabled);
				settings.enableHDR = enabled;
				settings.hdrAutoDetected = true;
				logger::info("[HDR] Auto-configured HDR based on display: {}", enabled ? "enabled" : "disabled");
			}
			enableHDR = settings.enableHDR;
		}
		// The session's first value stays: a later change of kMAIN's format is fatal.
		if (!startedWithHdr)
			startedWithHdr = enableHDR;
		enableHDR = *startedWithHdr;
		setting->data.b = enableHDR;
		logger::info("[HDR Display] bUse64bitsHDRRenderTarget set to {}, as HDR is", enableHDR);
	} else {
		logger::warn("[HDR Display] bUse64bitsHDRRenderTarget ini setting not found");
	}
}

namespace
{
	// Planned as R16G16B16A16_FLOAT.
	constexpr RE::RENDER_TARGETS::RENDER_TARGET kLDRTargets[] = {
		RE::RENDER_TARGETS::kMENUBG,
		RE::RENDER_TARGETS::kLDR_DOWNSAMPLE0,
		RE::RENDER_TARGETS::kLDR_BLURSWAP,
		RE::RENDER_TARGETS::kBLURFULL_BUFFER,
		RE::RENDER_TARGETS::kIMAGESPACE_TEMP_COPY,
		RE::RENDER_TARGETS::kIMAGESPACE_TEMP_COPY2,
		// TAA's feedback luma exceeds 1.0 above paper white. ImageSpace::TAAHistory0/1 take this format too.
		RE::RENDER_TARGETS::kTEMPORAL_AA_ACCUMULATION_1,
		RE::RENDER_TARGETS::kTEMPORAL_AA_ACCUMULATION_2,
		// The water form keeps its colour history in PQ, which bands in 8 bits.
		RE::RENDER_TARGETS::kTEMPORAL_AA_WATER_1,
		RE::RENDER_TARGETS::kTEMPORAL_AA_WATER_2,
		RE::RENDER_TARGETS::kTEMPORAL_AA_UI_ACCUMULATION_1,
		RE::RENDER_TARGETS::kTEMPORAL_AA_UI_ACCUMULATION_2,
	};

	/**
	* @brief Writes the HDR setting, while the display takes HDR10, as a frame variable and as the swap chain's colour space. Both reach the
	* frame in one revision, so the composite and the swap chain switch together, also when Windows' HDR switch goes off. Render thread.
	*/
	void RaiseHdrVariable(bool a_enableHDR, std::string_view a_writer)
	{
		namespace Vars = RenderGraph::Frame::Vars;
		const bool shown = a_enableHDR && RenderGraph::Engine::Native::Presentation::Get().OutputTakesHdr10().value_or(false);
		static bool s_withheld = false;
		if (const bool withheld = a_enableHDR && !shown; std::exchange(s_withheld, withheld) != withheld)
			logger::info("[HDR] {}", withheld ? "HDR is on, but the display does not take HDR10: the frame is SDR" : a_enableHDR ? "the display takes HDR10 again" :
																																   "HDR is off");
		Vars::Set(Vars::HdrEnabled(), shown, a_writer);
		RenderGraph::Engine::Native::Presentation::Get().WantHdr(shown);
	}
}

void HDRDisplay::PostPostLoad()
{
	if (!globals::features::upscaling.loaded) {
		logger::info("[HDR Display] Installing HDR pipeline hooks (Upscaling not loaded)");
		stl::write_thunk_call<HDR_Main_UpdateJitter>(Util::VersionedRelocation::RendererBeginJitterCall());
	}

	for (auto targetId : kLDRTargets)
		RenderGraph::Engine::Targets::PlanTarget(targetId, { .owner = "HDR Display", .format = DXGI_FORMAT_R16G16B16A16_FLOAT });
}

void HDRDisplay::SetupResources()
{
	DetectHDR();

	bool enableHDR;
	{
		std::lock_guard<std::mutex> lock(settingsMutex);
		enableHDR = settings.enableHDR;
	}
	RaiseHdrVariable(enableHDR, "HDRDisplay::SetupResources");

	RefreshDisplayLuminance();

	HDRDisplayPasses::Get().Setup();
}

bool HDRDisplay::IsHDREnabledForFrame() const
{
	return loaded && RenderGraph::Frame::Vars::Adopted(RenderGraph::Frame::Vars::HdrEnabled());
}

void HDRDisplay::BeginRenderFrame()
{
	bool requestedHDR;
	{
		std::lock_guard<std::mutex> lock(settingsMutex);
		requestedHDR = settings.enableHDR;
	}
	// The presenter asked for its swap chain at the same adoption, so no frame presents into the other colour space.
	static bool s_adopted = false;
	if (const bool adopted = IsHDREnabledForFrame(); std::exchange(s_adopted, adopted) != adopted) {
		logger::info("HDR: enableHDR={} adopted with the frame revision (the setting is {})", adopted, requestedHDR);
		RefreshDisplayLuminance();
	}
	RaiseHdrVariable(requestedHDR, "HDRDisplay::BeginRenderFrame");
}

void HDRDisplay::PrepareMovieDraw()
{
	if (!UsesDeferredPresentComposite())
		return;
	movieDrawnFrame = globals::state->frameCount;
}

bool HDRDisplay::UsesDeferredPresentComposite() const
{
	return IsHDREnabledForFrame() && HDRDisplayPasses::Get().IsActive();
}

void HDRDisplay::ApplyHDR()
{
	ZoneScoped;
	HDRDisplayPasses::Get().Compose(FrameHDRData());
}

void HDRDisplay::RefreshDisplayLuminance() const
{
	// On an SDR output MaxLuminance is EDID metadata, often far above what the panel can show, so the UI says which it is.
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

HDRDisplay::HDROutputConstants HDRDisplay::FrameHDRData()
{
	std::lock_guard<std::mutex> lock(settingsMutex);
	const bool isMovie = movieDrawnFrame == globals::state->frameCount;
	bool isMainOrLoadingMenu = globals::state->IsMainOrLoadingMenuOpen() || isMovie;
	// Linear Lighting keeps the pipeline linear throughout.
	// Without it, ISHDR gamma-encodes its output even in HDR mode.
	bool isSceneLinear = globals::features::linearLighting.IsLinearLightingActive() && !isMainOrLoadingMenu && !globals::state->IsFlatWorldMapOpen();

	const bool applyAutoHDR = globals::features::effects11.ReplacedTonemapperThisFrame();
	float effectivePeakNits = static_cast<float>(applyAutoHDR ? std::min(settings.hdrPeakNits, kAutoHDRMaxNits) : settings.hdrPeakNits);

	HDROutputConstants data{};
	data.paperWhite = static_cast<float>(settings.hdrPaperWhite);
	data.peakNits = effectivePeakNits;
	data.uiBrightness = settings.hdrUIBrightness;
	data.isSceneLinear = isSceneLinear ? 1.f : 0.f;
	data.isMainOrLoadingMenu = isMainOrLoadingMenu ? 1.f : 0.f;
	data.omitScene = isMovie ? 1.f : 0.f;
	// Effects11 ENB presets are SDR; Jiaye SDR-only tonemappers opt in via Color Grading AutoHDR.
	data.applyAutoHDR = (applyAutoHDR || globals::features::postProcessing.WantsAutoHDR()) ? 1.f : 0.f;
	return data;
}
