#include "Profiler.h"
#include "Utils/Clocks.h"

#include <algorithm>
#include <string_view>
#include <unordered_map>

float Profiler::RollingHistory::GetAverage() const
{
	if (count == 0)
		return lastMs;
	float sum = 0.0f;
	for (uint32_t i = 0; i < count; i++)
		sum += history[i];
	return sum / static_cast<float>(count);
}

float Profiler::RollingHistory::GetPercentile(float p) const
{
	if (count == 0)
		return lastMs;

	if (sortedDirty) {
		std::copy_n(history, count, sorted.begin());
		std::sort(sorted.begin(), sorted.begin() + count);
		sortedDirty = false;
	}

	float idx = (p / 100.0f) * static_cast<float>(count - 1);
	uint32_t lo = static_cast<uint32_t>(idx);
	uint32_t hi = std::min(lo + 1, count - 1);
	float frac = idx - static_cast<float>(lo);
	return sorted[lo] * (1.0f - frac) + sorted[hi] * frac;
}

void Profiler::EndFrame()
{
	const auto now = Util::ClockTicks();
	if (lastFrameTicks != 0)
		frameHistory.PushSample(static_cast<float>(Util::TicksToMs(now - lastFrameTicks)));
	lastFrameTicks = now;

	const auto frame = frameCounter.fetch_add(1, std::memory_order_relaxed) + 1;
	if (IsActive())
		std::erase_if(timers, [frame](const Timer& a_timer) { return frame - a_timer.lastFrame >= kTimerRetireFrames; });
}

void Profiler::AddFrame(std::span<const PassTime> a_passes)
{
	std::unordered_map<std::string_view, float> times;
	for (const auto& pass : a_passes)
		times[pass.name] += pass.ms;

	const auto sample = [&](Timer& a_timer) {
		const auto time = times.find(a_timer.name);
		if (time == times.end())
			return;
		a_timer.gpu.PushSample(time->second);
		a_timer.lastFrame = frameCounter.load(std::memory_order_relaxed);
		times.erase(time);
	};
	for (auto& timer : timers)
		sample(timer);
	// What is left has no timer yet.
	for (const auto& pass : a_passes)
		if (times.contains(pass.name))
			sample(timers.emplace_back(Timer{ .name = pass.name }));
}

float Profiler::GetTotalTimeMs() const
{
	float total = 0.0f;
	for (const auto& timer : timers)
		total += timer.gpu.lastMs;
	return total;
}

Profiler::FrameStats Profiler::GetFrameStats() const
{
	return {
		.lastMs = frameHistory.lastMs,
		.avgMs = frameHistory.GetAverage(),
		.p95Ms = frameHistory.GetPercentile(95.0f),
		.p99Ms = frameHistory.GetPercentile(99.0f),
		.count = frameHistory.count
	};
}
