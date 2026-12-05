// Frame pacing for the Upscaling feature: the frame-rate cap, the display refresh rate, the
// present mode preference and the present call frame generation wraps.
// It is kept apart from Upscaling.cpp because it decides when frames are shown, not how they
// are rendered or upscaled.

#include "Features/Upscaling.h"

#include "DxvkLoader.h"
#include "Features/Upscaling/DXVKInterop.h"
#include "Features/Upscaling/DxvkPresenter.h"
#include "Features/Upscaling/FrameGenController.h"
#include "Features/Upscaling/PresentationRevision.h"
#include "Features/Upscaling/Streamline.h"
#include "Utils/Game.h"
#include <Windows.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <mutex>

bool Upscaling::GetEffectiveReflex() const
{
	if (IsFrameGenerationActive()) {
		switch (GetFrameGenMethod()) {
		case FrameGenMethod::kDLSSG:
			// Required: sl.dlss_g reports eFailReflexNotDetectedAtRuntime and generates nothing
			// without it. Reflex's frame limiter works on this path.
			return true;
		case FrameGenMethod::kFSR:
			// Off. FidelityFX's replacement swapchain owns present, and Reflex paces through the
			// present it owns, so the limit it is handed cannot be applied. It gives no latency
			// benefit either: DXVK's SyncFrameLatency already holds the queue at about one frame,
			// and low-latency mode does not improve this path's pacing.
			return false;
		default:
			break;
		}
	}
	return settings.reflexEnabled;
}

int Upscaling::GetMonitorRefreshRate() const
{
	// Re-query rather than trust the rate latched at swapchain creation. The display is still
	// settling then -- the mode changes under us during startup -- and latching that pinned the
	// frame cap for the whole session: the main menu ran at 10 fps because the target is
	// refresh/divisor and FSR-FG halves it again, so a stale 60 Hz became a 10 fps rendered cap
	// while the real rate was far higher. GetRenderedFrameRateLimit is called once per input
	// poll, so the result is cached for a second; QueryDisplayConfig is far too heavy per frame.
	static std::mutex s_mutex;
	static double s_cachedHz = 0.0;
	static std::chrono::steady_clock::time_point s_lastQuery{};

	const auto now = std::chrono::steady_clock::now();
	std::lock_guard lock(s_mutex);
	if (s_cachedHz < 1.0 || now - s_lastQuery >= std::chrono::seconds(1)) {
		s_lastQuery = now;
		double queried = 0.0;
		if (auto* chain = globals::d3d::swapChain) {
			DXGI_SWAP_CHAIN_DESC desc{};
			if (SUCCEEDED(chain->GetDesc(&desc)) && desc.OutputWindow)
				queried = GetRefreshRate(desc.OutputWindow);
		}
		if (queried < 1.0) {
			DEVMODEA dm{};
			dm.dmSize = sizeof(dm);
			if (EnumDisplaySettingsA(nullptr, ENUM_CURRENT_SETTINGS, &dm) &&
				(dm.dmFields & DM_DISPLAYFREQUENCY) && dm.dmDisplayFrequency > 1)
				queried = static_cast<double>(dm.dmDisplayFrequency);
		}
		// Only fall back to the creation-time value while nothing live has answered.
		if (queried < 1.0)
			queried = refreshRate;

		if (queried >= 1.0) {
			const int before = static_cast<int>(std::lround(s_cachedHz));
			const int after = static_cast<int>(std::lround(queried));
			if (before != after)
				logger::info("[Upscaling] display refresh {} Hz (was {})", after, before);
			s_cachedHz = queried;
		}
	}

	return s_cachedHz >= 1.0 ? static_cast<int>(std::lround(s_cachedHz)) : 60;
}

std::vector<int> Upscaling::FrameRateDivisorOptions(int a_refresh)
{
	// Offer only divisors that can still reach kMinTargetFps, then "Unlocked" as 0.
	std::vector<int> options;
	for (int d = 4; d >= 1; --d) {
		if (a_refresh / d >= kMinTargetFps)
			options.push_back(d);
	}
	if (options.empty())
		options.push_back(1);
	options.push_back(0);
	return options;
}

int Upscaling::ResolveFrameRateDivisor(int a_saved, int a_refresh)
{
	// Single source of truth for "which divisor is actually in force", shared by the settings UI
	// and GetTargetFrameRate so the number on screen and the number the limiter uses cannot
	// disagree. They did: a divisor saved against a faster display is not offered at a slower one,
	// the UI fell back to its own default while the limiter kept honouring the stale value, and the
	// menu ran at a fraction of the rate the setting claimed.
	if (a_saved <= 0)
		return 0;  // unlocked
	const std::vector<int> options = FrameRateDivisorOptions(a_refresh);
	for (int d : options) {
		if (d == a_saved)
			return a_saved;
	}
	// Not offered at this refresh rate: fall back to the fastest capped option, which is what the
	// stepper lands on and therefore what the user is shown.
	int best = 1;
	for (int d : options) {
		if (d > 0)
			best = std::min(best == 1 ? d : best, d);
	}
	return best;
}

uint32_t Upscaling::GetPresentModePreference() const
{
	// Match the Streamline sample, which is NVIDIA's reference for DLSS-G presentation on Vulkan.
	// donut's DeviceManager_VK.cpp builds its swapchain with
	//
	//     .setPresentMode(vsyncEnabled ? vk::PresentModeKHR::eFifo : vk::PresentModeKHR::eImmediate)
	//
	// and nothing in the sample varies that by frame-generation method or frame cap. MAILBOX is
	// never used. So the mode follows the sync interval and nothing else: 0 (tear-free) with vsync
	// on gives FIFO, 1 (tearing) with vsync off gives IMMEDIATE.
	//
	// This replaces a cap-dependent heuristic that picked MAILBOX whenever a frame cap was in
	// force. See tools/pacing/README.md -- PresentMon rates MAILBOX far better for DLSS-G, but it
	// cannot see through software flip metering, which submits the frame pair together and spaces
	// the flips below the level PresentMon observes.
	return settings.vsync ? 0u : 1u;
}

void Upscaling::UpdatePresentModePreference()
{
	if (!loaded || !DxvkLoader::IsLoaded())
		return;
	static uint32_t s_applied = UINT32_MAX;
	const uint32_t desired = GetPresentModePreference();
	if (s_applied == desired)
		return;
	const bool first = s_applied == UINT32_MAX;
	s_applied = desired;
	// Presenter::pickPresentMode reads the preference at swapchain creation, so an already-created
	// swapchain keeps the old mode until it is rebuilt. Skip the recreate on the first call, which
	// only records what Load() already pushed.
	if (first)
		FrameGen::DxvkPresenter::Get().PresetTearing(desired != 0);
	else {
		logger::info("[Upscaling] present mode preference -> {} (vsync {}, frame rate {})",
			desired ? "tearing" : "tear-free",
			settings.vsync ? "on" : "off",
			settings.frameRateLimitDivisor <= 0 ? "unlocked" : "capped");
		const auto method = !IsFrameGenerationActive()                      ? FrameGen::Method::kNone :
		                    GetFrameGenMethod() == FrameGenMethod::kDLSSG ? FrameGen::Method::kDLSSG :
		                                                                    FrameGen::Method::kFSR;
		FrameGen::PresentationRevision::Request(FrameGen::Controller::Presentation(method), "frame-rate setting changed present mode");
	}
}

double Upscaling::GetTargetFrameRate() const
{
	if (!loaded)
		return 0.0;
	const int divisor = settings.frameRateLimitDivisor;

	// Vertical sync is itself a cap at the refresh rate, so "unlocked" cannot mean unpaced here.
	// With frame generation an external layer owns the present: FFX's replacement returns at once
	// instead of blocking on vblank, so without this cap nothing throttles the render thread and it
	// renders frames that are never shown.
	if (divisor <= 0 && settings.vsync)
		return std::max(1.0, static_cast<double>(GetMonitorRefreshRate()));

	if (divisor <= 0) {
		// Unlocked means unlocked, for every frame-generation method. A DLSS-G cap lands on the
		// presented cadence (GetRenderedFrameRateLimit), so capping at the refresh rate would halve
		// the rendered rate with 2x generation, and raise input latency. The divisor gives
		// generation headroom when it is wanted.
		return 0.0;
	}
	const int refresh = GetMonitorRefreshRate();

	// Honour the same floor the settings UI applies when it builds the divisor list
	// (refresh / d >= kMinTargetFps), so a divisor saved against a faster display does not cap the
	// game before the UI is first drawn and rewrites it.
	const int effective = ResolveFrameRateDivisor(divisor, refresh);
	if (effective != divisor) {
		static int s_reported = 0;
		if (std::exchange(s_reported, effective) != effective)
			logger::info("[Upscaling] frame-rate divisor {} not offered at {} Hz; using {} ({} fps)",
				divisor, refresh, effective, refresh / std::max(1, effective));
	}

	// Not rounded to a whole frame rate: the target is a submultiple of the display refresh. At
	// 165 Hz a divisor of 4 is 41.25 fps, exactly four refresh intervals; 41 fps would drift a
	// refresh interval about once a second and slip a frame.
	return std::max(1.0, static_cast<double>(refresh) / effective);
}

uint32_t Upscaling::GetFixedDLSSGMultiplier() const
{
	uint32_t multiplier = std::clamp(settings.frameGenMultiplier.Get(), 2u, 6u);
	const uint32_t maxFrames = Streamline::GetSingleton()->GetDLSSGMaxFramesToGenerate();
	if (maxFrames > 0u)
		multiplier = std::min(multiplier, maxFrames + 1u);
	return multiplier;
}

double Upscaling::GetRenderedFrameRateLimit() const
{
	const double targetFps = GetTargetFrameRate();
	if (targetFps <= 0 || !IsFrameGenerationActive())
		return static_cast<double>(targetFps);

	switch (GetFrameGenMethod()) {
	case FrameGenMethod::kFSR: {
		// FFX's replacement swapchain owns the present loop, so the limiter sees rendered frames
		// only: the target is divided by what FFX presents per rendered frame. That is not always 2:
		// where the render pass supplies no interpolation inputs (the main menu, load screens) FFX
		// presents one frame per rendered frame and passes them through.
		const uint32_t presented = Streamline::GetSingleton()->GetFrameGenerationMultiplier();
		return static_cast<double>(targetFps) / static_cast<double>(std::max(1u, presented));
	}
	case FrameGenMethod::kDLSSG:
		// sl.dlss_g emits its generated frame from inside the present that Reflex's frame limit
		// throttles, so the limit lands on the presented cadence. The limiter gets the output
		// target undivided, and DLSS-G's pacing derives the rendered cadence from it.
		return static_cast<double>(targetFps);
	default:
		return static_cast<double>(targetFps);
	}
}

HRESULT Upscaling::PresentWithFrameGeneration(IDXGISwapChain* a_swapChain, UINT a_syncInterval, UINT a_flags,
	const std::function<HRESULT(IDXGISwapChain*, UINT, UINT)>& a_present)
{
	auto* dxvk = DXVKInterop::GetSingleton();
	auto* streamline = Streamline::GetSingleton();
	auto requestFaultTeardown = [&](const char* a_reason) -> HRESULT {
		logger::error("[Upscaling] {} - disabling frame generation", a_reason);
		settings.frameGeneration = false;
		const auto display = Util::DisplaySize();
		const uint32_t displayWidth = static_cast<uint32_t>(display.x);
		const uint32_t displayHeight = static_cast<uint32_t>(display.y);
		if (streamline->IsDLSSGLoaded() &&
			!streamline->SetDLSSGMode(false, displayWidth, displayHeight)) {
			logger::error("[Upscaling] DLSS-G mode-off failed; continuing with device-idle teardown");
		}
		const bool completionProven = FrameGen::ActivePresenter().Quiesce(FrameGen::Method::kDLSSG);
		if (!completionProven) {
			// Deferring suppresses this present. That is correct for a transient fault, but only
			// while the wait can still succeed -- see the device-lost check at the top, which is
			// what stops this becoming permanent.
			static bool deferralReported = false;
			if (!std::exchange(deferralReported, true))
				logger::error("[Upscaling] frame-generation fault teardown deferred because GPU completion could not be proven");
			return DXGI_STATUS_OCCLUDED;
		}
		if (streamline->IsFSRFGLoaded() &&
			!streamline->DiscardFSRFrameGenerationPreparedFrame()) {
			logger::critical("[Upscaling] FSR prepared frame could not be discarded safely; present blocked");
			return E_FAIL;
		}
		streamline->SetDLSSGDesiredLoaded(false);
		streamline->SetFSRFGDesiredLoaded(false);
		FrameGen::ActivePresenter().RequestConfig(FrameGen::Controller::Presentation(FrameGen::Method::kNone), a_reason);
		FrameGen::Controller::GetSingleton()->NotifyFaultTeardownRequested();
		return a_present(a_swapChain, 0, a_flags);
	};
	if (dxvk->HasCommandRingFault()) {
		settings.frameGeneration = false;
		if (streamline->IsDLSSGLoaded() || streamline->IsFSRFGLoaded())
			return requestFaultTeardown("Vulkan frame-generation dispatch fault");
		return a_present(a_swapChain, a_syncInterval, a_flags);
	}

	if (!IsFrameGenerationActive())
		return a_present(a_swapChain, a_syncInterval, a_flags);

	auto fgMethod = GetFrameGenMethod();
	FrameGen::ActivePresenter().BeforePresent(fgMethod == FrameGenMethod::kDLSSG ? FrameGen::Method::kDLSSG : FrameGen::Method::kFSR);
	if (fgMethod != FrameGenMethod::kDLSSG) {
		// FSR-FG needs the same every-present guarantee DLSS-G gets below: on frames where the
		// render pass prepared no interpolation frame -- the main menu, load screens, anywhere
		// Main_UpdateJitter does not run -- discard whatever FFX still holds so it passes the real
		// frame through instead of interpolating stale contents onto a black screen.
		(void)streamline->EnsureFSRFGPresentState();
		return a_present(a_swapChain, a_syncInterval, a_flags);
	}

	// DLSS-G requires a valid or passthrough tag for every present -- but only once it actually owns
	// the present. Between selecting it and sl.dlss_g being loaded (a swapchain recreate apart), the
	// tag path legitimately has nothing to do, and treating that as a fault tore frame generation
	// down on every enable.
	if (!streamline->IsDLSSGLoaded())
		return a_present(a_swapChain, a_syncInterval, a_flags);

	(void)streamline->EnsureDLSSGPresentTag();
	return a_present(a_swapChain, a_syncInterval, a_flags);
}

/*
* Copyright (c) 2022-2023 NVIDIA CORPORATION. All rights reserved
*
* Permission is hereby granted, free of charge, to any person obtaining a copy
* of this software and associated documentation files (the "Software"), to deal
* in the Software without restriction, including without limitation the rights
* to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
* copies of the Software, and to permit persons to whom the Software is
* furnished to do so, subject to the following conditions:
*
* The above copyright notice and this permission notice shall be included in all
* copies or substantial portions of the Software.
*
* THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
* IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
* FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
* AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
* LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
* OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
* SOFTWARE.
*/

double Upscaling::GetRefreshRate(HWND a_window)
{
	HMONITOR monitor = MonitorFromWindow(a_window, MONITOR_DEFAULTTONEAREST);
	MONITORINFOEXW info;
	info.cbSize = sizeof(info);
	if (GetMonitorInfoW(monitor, &info) != 0) {
		UINT32 requiredPaths, requiredModes;
		if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &requiredPaths, &requiredModes) == ERROR_SUCCESS) {
			std::vector<DISPLAYCONFIG_PATH_INFO> paths(requiredPaths);
			std::vector<DISPLAYCONFIG_MODE_INFO> modes2(requiredModes);
			if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &requiredPaths, paths.data(), &requiredModes, modes2.data(), nullptr) == ERROR_SUCCESS) {
				for (auto& p : paths) {
					DISPLAYCONFIG_SOURCE_DEVICE_NAME sourceName;
					sourceName.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
					sourceName.header.size = sizeof(sourceName);
					sourceName.header.adapterId = p.sourceInfo.adapterId;
					sourceName.header.id = p.sourceInfo.id;
					if (DisplayConfigGetDeviceInfo(&sourceName.header) == ERROR_SUCCESS && wcscmp(info.szDevice, sourceName.viewGdiDeviceName) == 0) {
						UINT numerator = p.targetInfo.refreshRate.Numerator;
						UINT denominator = p.targetInfo.refreshRate.Denominator;
						return (double)numerator / (double)denominator;
					}
				}
			}
		}
	}
	logger::error("Failed to retrieve refresh rate from swap chain");
	return 60;
}
