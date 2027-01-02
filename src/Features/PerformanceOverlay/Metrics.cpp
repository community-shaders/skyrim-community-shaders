#include "Metrics.h"

#include "Features/Upscaling.h"
#include "Features/Upscaling/Streamline.h"
#include "Globals.h"
#include "Input/InputThread.h"
#include "Snapshot/Publication.h"
#include "Utils/Clocks.h"
#include "Utils/FrameTiming.h"
#include "Utils/PerfUtils.h"
#include "Utils/Switches.h"

#include <algorithm>
#include <array>
#include <numeric>
#include <utility>

namespace
{
	constexpr float kEmptyMs = 1000.0f / 60.0f;  // the average of a history without frames yet
	constexpr float kGraphMinMs = 2.0f;          // a graph's lowest top
	constexpr float kGraphMaxMs = 100.0f;        // the frame time graphs' highest top
	constexpr float kUpdateGraphMaxMs = 250.0f;  // the update graph's: a long update shows whole
	constexpr float kInputGraphMin = 125.0f;     // events a second
	constexpr float kInputGraphMax = 1.0e5f;
	constexpr float kGraphShrink = 0.15f;  // of the way down to the new top, a frame

	/**
	 * @brief A graph's top, within a_floor and a_ceiling: a little over the longest value in the history and at least twice the average, so
	 * small jitter doesn't fill the graph. It grows at once to show a spike and shrinks slowly.
	 */
	float GraphTop(std::span<const float> a_history, float a_current, float a_empty, float a_floor, float a_ceiling)
	{
		double sum = 0.0;
		std::size_t n = 0;
		float longest = 0.0f;
		for (float v : a_history) {
			if (v <= 0.0f)
				continue;
			sum += v;
			++n;
			longest = (std::max)(longest, v);
		}
		const float avg = n ? static_cast<float>(sum / static_cast<double>(n)) : a_empty;
		const float top = std::clamp((std::max)(avg * 2.0f, longest * 1.1f), a_floor, a_ceiling);
		return top > a_current ? top : a_current + kGraphShrink * (top - a_current);
	}

	/** @brief CS_FRAME_RATE_LOG: a line every five seconds with the mean rates since the last one. */
	void LogFrameRate(std::span<const float> a_presents, float a_seconds)
	{
		static const bool on = Switches::On("CS_FRAME_RATE_LOG");
		if (!on)
			return;
		static float seconds = 0.0f, presentMs = 0.0f, longestMs = 0.0f;
		static std::uint32_t presents = 0;
		static std::uint64_t snapshot = Snapshot::CurrentId();
		seconds += a_seconds;
		for (const float interval : a_presents) {
			presentMs += interval;
			longestMs = (std::max)(longestMs, interval);
			++presents;
		}
		if (seconds < 5.0f || presents == 0)
			return;
		const float meanMs = presentMs / static_cast<float>(presents);
		// One id an update, so this counts the dropped ones too.
		const std::uint64_t now = Snapshot::CurrentId();
		const auto updates = static_cast<float>(now - std::exchange(snapshot, now)) / seconds;
		logger::info("[Perf] rendered {:.1f} fps ({:.2f} ms), longest {:.2f} ms | game {:.1f} updates/s | fg={} mult={}", Util::CalcFPS(meanMs), meanMs, longestMs, updates,
			FrameGen::Name(globals::features::upscaling.FrameGenerationMethod()),
			Streamline::GetSingleton()->GetFrameGenerationMultiplier());
		seconds = presentMs = longestMs = 0.0f;
		presents = 0;
	}

	// How long FSR-FG's counter of presented frames may stand still before the multiplier stands in for it.
	constexpr float kMaxStalledSeconds = 0.5f;

	/** @brief What a counter gained, 0 when it started over. */
	double Gain(std::uint64_t a_now, std::uint64_t a_start)
	{
		return a_now > a_start ? static_cast<double>(a_now - a_start) : 0.0;
	}
}

void OverlayMetrics::Rates::SetMs(float a_ms)
{
	ms = a_ms;
	fps = Util::CalcFPS(a_ms);
}

void OverlayMetrics::Rates::Summarise()
{
	std::vector<float> v;
	v.reserve(history.GetData().size());
	for (float s : history.GetData())
		if (s > 0.0f)
			v.push_back(s);
	if (v.empty()) {
		avgFps = lowFps = minMs = maxMs = 0.0f;
		return;
	}
	const auto fpsOfMean = [](auto a_begin, auto a_end) {
		return static_cast<float>(1000.0 * static_cast<double>(a_end - a_begin) / std::accumulate(a_begin, a_end, 0.0));
	};
	std::ranges::sort(v);
	minMs = v.front();
	maxMs = v.back();
	avgFps = fpsOfMean(v.begin(), v.end());
	// The mean of the worst one percent, so a few long frames show as a number.
	const auto worst = static_cast<std::ptrdiff_t>((std::max)(std::size_t{ 1 }, v.size() / 100));
	lowFps = fpsOfMean(v.end() - worst, v.end());
}

OverlayMetrics::Counters OverlayMetrics::Counters::Now()
{
	const auto passes = FrameTiming::Passes();
	Counters c{
		.waitMs = FrameTiming::TotalWaitMs(),
		.renderCpuMs = FrameTiming::ThreadCpuMs(FrameTiming::Thread::Render),
		.mainCpuMs = FrameTiming::ThreadCpuMs(FrameTiming::Thread::Main),
		.submitCpuMs = FrameTiming::ThreadCpuMs(FrameTiming::Thread::Submit),
		.passes = passes.passes,
		.laneSteps = passes.laneSteps,
		.snapshot = Snapshot::CurrentId(),
	};
	if (Input::Thread::Running()) {
		const auto input = Input::Thread::Read();
		c.mouseEvents = input.reports + input.fallbackReads;
		c.padPolls = input.padPolls;
		c.padConnected = input.padConnected;
	}
	return c;
}

void OverlayMetrics::Resize(int a_historySize)
{
	const auto size = static_cast<std::size_t>(a_historySize);
	for (auto* rates : { &rendered, &presented, &updates })
		rates->history.Resize(size);
	inputRates.Resize(size);
}

void OverlayMetrics::UpdateInput(float a_seconds)
{
	if (!Input::Thread::Running())
		return;
	// Raw Input reports only while the mouse moves, so a still mouse reads 0.
	const auto input = Input::Thread::Read();
	const std::uint64_t events = input.reports + input.fallbackReads;
	if (lastMouseEvents && a_seconds > 0.0f)
		inputRates.Push(static_cast<float>(Gain(events, *lastMouseEvents) / a_seconds));
	lastMouseEvents = events;
}

double OverlayMetrics::CountPresented(float a_seconds, std::size_t a_rendered)
{
	// The FSR-FG swapchain's own counter of presented frames gives the true rate. The multiplier reads 1 on any present without a
	// prepared frame, which is common with FSR-FG, so its rate would flicker. The counter is never reset, so after a switch to DLSS-G
	// it holds a stale value: choose by who owns present, not by whether it reads zero.
	auto* streamline = Streamline::GetSingleton();
	const bool fsrOwnsPresent = globals::features::upscaling.FrameGenerationMethod() == FrameGen::Method::kFSR;
	const std::uint64_t counter = fsrOwnsPresent ? streamline->GetTotalPresentedFrames() : 0;
	const std::uint64_t last = std::exchange(lastPresentedFrames, counter);
	if (fsrOwnsPresent) {
		if (last != 0 && counter > last) {
			// Per frame, not averaged, so the two graphs compare. The frames share the time since the counter last moved, unless it stood
			// still for so long that the multiplier stood in.
			const auto frames = static_cast<double>(counter - last);
			const float seconds = a_seconds + (presentedStalledSeconds <= kMaxStalledSeconds ? presentedStalledSeconds : 0.0f);
			presentedMs = static_cast<float>(seconds * 1000.0 / frames);
			presentedStalledSeconds = 0.0f;
			return frames;
		}
		// The counter stands still while the game is paused or a menu is up. It stays at zero until sl.fsr_g's present loop publishes
		// it, and a swapchain recreate (a vsync toggle, a change of the method) freezes it: then the multiplier has to do.
		presentedStalledSeconds += a_seconds;
		if (presentedMs > 0.0f && presentedStalledSeconds <= kMaxStalledSeconds)
			return 0.0;
	}
	// DLSS-G publishes no such counter.
	const auto multiplier = static_cast<float>((std::max)(streamline->GetFrameGenerationMultiplier(), 2u));
	presentedMs = frameMs / multiplier;
	return static_cast<double>(a_rendered) * multiplier;
}

void OverlayMetrics::Update(int a_historySize, float a_readoutSeconds, bool a_visible)
{
	const bool wasFrameGeneration = std::exchange(frameGeneration, globals::features::upscaling.IsFrameGenerationActive());
	if (frameGeneration && !wasFrameGeneration) {
		// Each session starts empty rather than with an earlier one's frames.
		presented = {};
		presentedMs = 0.0f;
		presentedStalledSeconds = 0.0f;
		lastPresentedFrames = 0;
	}
	Resize(a_historySize);

	FrameTiming::RegisterThread(FrameTiming::Thread::Render);

	const std::int64_t now = Util::ClockTicks();
	const std::int64_t last = std::exchange(lastUpdate, now);
	if (last == 0) {
		// No earlier frame to measure from
		window.start = Counters::Now();
		return;
	}
	const auto elapsedMs = static_cast<float>(Util::TicksToMs(now - last));
	const float seconds = elapsedMs / 1000.0f;

	// Stamped on the submission thread, where each frame is handed to the swap chain. This thread's loop can run unevenly while the
	// presents stay even, and the reverse.
	std::array<float, 64> buffer{};
	std::size_t count = FrameTiming::TakePresentIntervals(buffer);
	if (count == 0 && !FrameTiming::Stamping()) {
		// Nothing stamps presents yet: this thread's own interval.
		buffer[0] = elapsedMs;
		count = 1;
	}
	const auto intervals = std::span(buffer).first(count);
	for (const float interval : intervals) {
		frameMs = interval;
		rendered.history.Push(interval);
		window.presentMs += interval;
		window.maxPresentMs = (std::max)(window.maxPresentMs, interval);
	}
	window.presents += static_cast<std::uint32_t>(count);
	++window.renders;
	window.seconds += seconds;

	if (frameGeneration) {
		const double framesPresented = CountPresented(seconds, count);
		window.generatedPresents += framesPresented;
		window.generatedMs += elapsedMs;
		if (framesPresented > 0.0 && presentedMs > 0.0f)
			presented.history.Push(presentedMs);
	}

	std::array<float, 64> passes{};
	for (const float interval : std::span(passes).first(FrameTiming::TakeUpdateIntervals(passes)))
		updates.history.Push(interval);

	UpdateInput(seconds);

	if (a_visible) {
		for (auto* rates : { &rendered, &presented })
			rates->graphTop = GraphTop(rates->history.GetData(), rates->graphTop, kEmptyMs, kGraphMinMs, kGraphMaxMs);
		updates.graphTop = GraphTop(updates.history.GetData(), updates.graphTop, kEmptyMs, kGraphMinMs, kUpdateGraphMaxMs);
		inputGraphTop = GraphTop(inputRates.GetData(), inputGraphTop, kInputGraphMin, kInputGraphMin, kInputGraphMax);
	}

	LogFrameRate(intervals, seconds);

	if (window.seconds >= a_readoutSeconds) {
		MakeReadout();
		for (auto* rates : { &rendered, &presented, &updates })
			rates->Summarise();
	}
}

void OverlayMetrics::MakeReadout()
{
	// Means over the interval: a single sampled frame would jump in an uneven stream.
	const Window w = std::exchange(window, { .start = Counters::Now() });
	const Counters& start = w.start;
	const Counters& end = window.start;
	if (w.presents)
		rendered.SetMs(static_cast<float>(w.presentMs / w.presents));
	presented.SetMs(w.generatedPresents > 0.0 ? static_cast<float>(w.generatedMs / w.generatedPresents) : 0.0f);

	const double wallMs = w.seconds * 1000.0;
	const auto perSecond = [&](double a_count) { return static_cast<float>(a_count / w.seconds); };
	// A thread that never registered has no CPU time.
	const auto cpu = [&](double a_end, double a_start, double a_frames, float& a_perFrameMs, float& a_busy) {
		const double ms = a_end > 0.0 ? a_end - a_start : 0.0;
		a_perFrameMs = a_frames > 0.0 ? static_cast<float>(ms / a_frames) : 0.0f;
		a_busy = static_cast<float>(ms / wallMs);
	};
	auto& r = readout;
	r.maxPresentMs = w.maxPresentMs;
	r.rendersPerS = perSecond(w.renders);
	r.waitMs = static_cast<float>((end.waitMs - start.waitMs) / w.renders);
	cpu(end.renderCpuMs, start.renderCpuMs, w.renders, r.renderCpuMs, r.renderBusy);
	cpu(end.submitCpuMs, start.submitCpuMs, w.renders, r.submitCpuMs, r.submitBusy);
	// Without the lane, one game update per snapshot.
	const double passes = end.passes > start.passes ? Gain(end.passes, start.passes) : Gain(end.snapshot, start.snapshot);
	cpu(end.mainCpuMs, start.mainCpuMs, passes, r.mainCpuMs, r.mainBusy);
	r.mainPassesPerS = perSecond(passes);
	r.laneStepsPerS = perSecond(Gain(end.laneSteps, start.laneSteps));
	r.rendersOnMain = FrameTiming::SameThread(FrameTiming::Thread::Main, FrameTiming::Thread::Render);
	r.mousePerS = perSecond(Gain(end.mouseEvents, start.mouseEvents));
	r.padPerS = end.padConnected ? perSecond(Gain(end.padPolls, start.padPolls)) : 0.0f;
}
