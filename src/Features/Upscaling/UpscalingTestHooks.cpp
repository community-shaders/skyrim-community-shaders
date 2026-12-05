// Test-run hooks for the Upscaling feature: the upscale method and frame generation switches a
// test command asks for, and the [FGTEST] log lines test runs read.
// It is kept apart from Upscaling.cpp so test-only code does not sit in the render path's file.

#include "Features/Upscaling.h"

#include "Menu.h"
#include "Snapshot/Publication.h"
#include "Testing/Testing.h"
#include "Features/Upscaling/Streamline.h"
#include <Windows.h>
#include <algorithm>
#include <format>

void Upscaling::ApplyTestRequests()
{
	// A test run's upscale method (RequestUpscaleTest), as the menu's stepper sets it. The setting raises its event, and the
	// frame revision that carries it switches the method in with its textures and builds.
	if (const int request = s_upscaleTestRequest.exchange(-1, std::memory_order_relaxed); request >= 0) {
		settings.upscaleMethod = static_cast<uint>(request);
		logger::info("[UPTEST] upscale method {} (now {})", magic_enum::enum_name(static_cast<UpscaleMethod>(request)), magic_enum::enum_name(GetUpscaleMethod()));
	}
	// A test run's frame generation switch (RequestFrameGenTest), as the menu's stepper makes it, written the same way.
	if (const int request = s_frameGenTestRequest.exchange(-1, std::memory_order_relaxed); request >= 0) {
		settings.frameGeneration = request != 0;
		if (request != 0)
			settings.frameGenMethod = static_cast<uint>(request == 2 ? FrameGenMethod::kDLSSG : FrameGenMethod::kFSR);
		logger::info("[FGTEST] switch: frame generation {}", request == 0 ? "off" : request == 2 ? "DLSS-G" : "FSR-FG");
	}
}

void Upscaling::LogFrameGenTestStats()
{
	if (Testing::Configured()) {  // The [FGTEST] line in test runs: frames rendered and FSR-FG's presents each second.
		static uint64_t secondTick = 0, lastTick = 0, lastPresented = 0;
		static uint32_t frames = 0, worst = 0, stalls = 0;
		const auto now = GetTickCount64();
		const auto& snapshot = Snapshot::Current();
		const bool paused = snapshot && snapshot->menus.paused;
		const auto describe = [&] {
			return std::format("presented x{}, setting {}x, fg {}, active {}, unusable {}, csMenu {}, paused {}, loaded {}", Streamline::GetSingleton()->GetFrameGenerationMultiplier(), settings.dlssgDynamic ? 0u : settings.frameGenMultiplier.Get(), settings.frameGeneration.Get(), IsFrameGenerationActive(), IsWindowUnusable(), globals::menu && globals::menu->ShouldSwallowInput(), paused, Streamline::GetSingleton()->IsDLSSGLoaded());
		};
		if (lastTick) {
			const auto frame = static_cast<uint32_t>(now - lastTick);
			worst = std::max(worst, frame);
			if (frame >= 150) {
				++stalls;
				logger::info("[FGTEST] stall {} ms; {}", frame, describe());
			}
		}
		lastTick = now;
		++frames;
		if (!secondTick)
			secondTick = now;
		if (now - secondTick >= 1000) {
			const uint64_t presented = Streamline::GetSingleton()->GetTotalPresentedFrames();
			logger::info("[FGTEST] {} fps, {} FSR-FG presents, worst {} ms, stalls {}; {}", frames, lastPresented ? presented - lastPresented : 0, worst, stalls, describe());
			lastPresented = presented;
			frames = worst = stalls = 0;
			secondTick = now;
		}
	}
}

void Upscaling::RequestUpscaleTest(int a_method)
{
	s_upscaleTestRequest.store(a_method, std::memory_order_relaxed);
}

void Upscaling::RequestFrameGenTest(int a_method)
{
	s_frameGenTestRequest.store(a_method, std::memory_order_relaxed);
}
