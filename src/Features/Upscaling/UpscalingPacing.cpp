// Frame pacing for the Upscaling feature: the frame-rate cap, the display refresh rate and the present call.

#include "Features/Upscaling.h"

#include "Features/Upscaling/ExternalLimits.h"
#include "Features/Upscaling/Streamline.h"
#include "RenderGraph/Async/Lanes.h"
#include "Utils/Game.h"
#include <Windows.h>
#include <algorithm>
#include <chrono>
#include <cmath>

bool Upscaling::GetEffectiveReflex() const
{
	// DLSS-G needs it: sl.dlss_g reports eFailReflexNotDetectedAtRuntime and generates nothing without it.
	// FSR-FG runs without it: FidelityFX's replacement swapchain owns the present, so low-latency mode does not
	// improve this path's pacing. The frame limit still holds (GetRenderedFrameRateLimit).
	return IsFrameGenerationActive() ? FrameGenerationMethod() == FrameGen::Method::kDLSSG : settings.reflexLowLatencyMode;
}

int Upscaling::GetMonitorRefreshRate() const
{
	if (const int live = displayRefreshHz.load(std::memory_order_acquire))
		return live;
	return refreshRate >= 1.0 ? static_cast<int>(std::lround(refreshRate)) : 60;
}

void Upscaling::PublishPacing()
{
	// The rate read when the swap chain is made can be wrong: the display mode still changes during startup. So it is read again once
	// a second. The query can take a millisecond, so it runs off the frame.
	static std::chrono::steady_clock::time_point s_nextQuery{};
	const auto now = std::chrono::steady_clock::now();
	if (loaded && now >= s_nextQuery) {
		s_nextQuery = now + std::chrono::seconds(1);
		DXGI_SWAP_CHAIN_DESC desc{};
		if (auto* chain = globals::d3d::swapChain; chain && SUCCEEDED(chain->GetDesc(&desc)) && desc.OutputWindow)
			(void)RenderGraph::Frame::Detach(RenderGraph::Frame::Executor::Streaming, "display refresh rate", [this, window = desc.OutputWindow] {
				const int hz = static_cast<int>(std::lround(GetRefreshRate(window)));
				if (hz < 1)
					return;
				if (const int before = displayRefreshHz.exchange(hz, std::memory_order_acq_rel); before != hz)
					logger::info("[Upscaling] display refresh {} Hz (was {})", hz, before);
			});
	}

	const bool dlssg = FrameGenerationMethod() == FrameGen::Method::kDLSSG;
	pollPacing.store({ .renderedLimit = static_cast<float>(GetRenderedFrameRateLimit()),
						 .externalLimitFactor = static_cast<std::uint16_t>(dlssg ? GetFrameGenerationFactor() : 1u),
						 .reflex = GetEffectiveReflex() },
		std::memory_order_release);
}

std::vector<int> Upscaling::FrameRateDivisorOptions(int a_refresh)
{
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
	if (a_saved <= 0)
		return 0;  // unlocked
	return std::ranges::contains(FrameRateDivisorOptions(a_refresh), a_saved) ? a_saved : 1;
}

double Upscaling::GetTargetFrameRate() const
{
	if (!loaded)
		return 0.0;
	const bool capped = settings.reflexUseFPSLimit && Streamline::GetSingleton()->IsReflexSupported();
	const double below = settings.limitBelowRefresh ? BelowRefresh(GetMonitorRefreshRate()) : 0.0;
	return ExternalLimits::Tighter(ExternalLimits::Tighter(GetFrameRateSettingLimit(), below), capped ? static_cast<double>(settings.reflexFPSLimit) : 0.0);
}

bool Upscaling::IsVsyncForcedOff(bool a_dlssg)
{
	return a_dlssg && !Streamline::GetSingleton()->IsDLSSGVsyncSupported();
}

bool Upscaling::IsVsyncForcedOff() const
{
	return IsVsyncForcedOff(FrameGenerationMethod() == FrameGen::Method::kDLSSG);
}

double Upscaling::GetFrameRateSettingLimit() const
{
	const int divisor = settings.frameRateLimitDivisor;

	// Vertical sync is itself a cap at the refresh rate, so "unlocked" cannot mean unpaced here.
	// With frame generation an external layer owns the present: FFX's replacement returns at once
	// instead of blocking on vblank, so without this cap nothing throttles the render thread and it
	// renders frames that are never shown.
	//
	// Without frame generation the display does hold the rate, but by blocking: finished frames then wait in line for it, a refresh of
	// input delay each. A limit at the refresh rate keeps the line empty.
	//
	// Without vertical sync, unlocked means unlocked, for every frame-generation method. A DLSS-G cap lands on the
	// presented cadence (GetRenderedFrameRateLimit), so capping at the refresh rate would halve
	// the rendered rate with 2x generation, and raise input latency.
	const int refresh = GetMonitorRefreshRate();
	if (divisor <= 0)
		return EffectiveVsync() ? std::max(1.0, static_cast<double>(refresh)) : 0.0;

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
	uint32_t multiplier = std::clamp(settings.frameGenMultiplier, 2u, 6u);
	const uint32_t maxFrames = Streamline::GetSingleton()->GetDLSSGMaxFramesToGenerate();
	if (maxFrames > 0u)
		multiplier = std::min(multiplier, maxFrames + 1u);
	return multiplier;
}

uint32_t Upscaling::GetFrameGenerationFactor() const
{
	const auto method = FrameGenerationMethod();
	if (method == FrameGen::Method::kNone || !presentHasInputs.load(std::memory_order_acquire))
		return 1;
	if (method == FrameGen::Method::kFSR)
		return 2;
	// Only DLSS-G knows the count it picks in its dynamic mode. That count is of the frames since the last query, so it is not used for
	// a fixed multiplier: it can change from query to query, and the limit would jump with it.
	return settings.dlssgDynamic ? std::max(1u, Streamline::GetSingleton()->GetFrameGenerationMultiplier()) : GetFixedDLSSGMultiplier();
}

double Upscaling::GetRenderedFrameRateLimit() const
{
	const double targetFps = GetTargetFrameRate();
	// sl.dlss_g emits its generated frame from inside the present that Reflex's frame limit
	// throttles, so the limit lands on the presented cadence and takes the target undivided.
	if (targetFps <= 0 || FrameGenerationMethod() != FrameGen::Method::kFSR)
		return targetFps;
	// FFX's replacement swapchain owns the present loop, so the limiter sees rendered frames only.
	return targetFps / GetFrameGenerationFactor();
}

void Upscaling::NotePresentInputs()
{
	if (IsFrameGenerationActive())
		presentHasInputs.store(Streamline::GetSingleton()->CheckFrameGenInputs(), std::memory_order_release);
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
						if (denominator)
							return (double)numerator / (double)denominator;
					}
				}
			}
		}
	}
	return 0;
}
