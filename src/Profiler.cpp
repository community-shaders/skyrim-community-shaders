#include "Profiler.h"
#include "Utils/Switches.h"

#include "DxvkExports.h"
#include "RenderGraph/DxvkOrgInterop.h"
#include "RenderGraph/GpuTimingSource.h"

#include <algorithm>
#include <span>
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

void Profiler::Initialize(ID3D11Device* device, ID3D11DeviceContext* a_context)
{
	Release();

	// CS_GPU_TIMERS=graph: no D3D11 query. The ranges keep their CPU times, and the GPU times are the render graph's
	// (AddExternalSample). This path needs no D3D11 device and no DXVK.
	if (GpuTimingSource::SelectedTimers() == GpuTimingSource::Timers::Graph) {
		d3d11Ranges = false;
		initialized = true;
		logger::info("[Profiler] GPU times from the render graph only (CS_GPU_TIMERS=graph): D3D11 ranges have CPU times only");
		return;
	}
	if (!device || !a_context) {
		logger::warn("Profiler disabled: no D3D11 device for its timestamp queries");
		return;
	}
	d3d11Ranges = true;
	context = a_context;

	for (auto& frame : frames) {
		D3D11_QUERY_DESC disjointDesc{};
		disjointDesc.Query = D3D11_QUERY_TIMESTAMP_DISJOINT;
		if (FAILED(device->CreateQuery(&disjointDesc, frame.disjoint.put()))) {
			Release();
			logger::warn("Profiler disabled: failed to create timestamp disjoint query");
			return;
		}

		frame.timers.resize(kMaxTimers);
		for (auto& timer : frame.timers) {
			D3D11_QUERY_DESC tsDesc{};
			tsDesc.Query = D3D11_QUERY_TIMESTAMP;
			if (FAILED(device->CreateQuery(&tsDesc, timer.begin.put())) ||
				FAILED(device->CreateQuery(&tsDesc, timer.end.put()))) {
				Release();
				logger::warn("Profiler disabled: failed to create timestamp query");
				return;
			}
		}
		frame.activeCount = 0;
		frame.inFlight = false;
	}

	// DXVK's timestamp queries are written at ALL_COMMANDS, so a pair inside one submission measures just
	// the work between them. A pair across a submission boundary (an implicit flush, the flush ahead of an
	// interop or render-graph submission) also counts the time the queue waited for the later submission,
	// so those samples are flagged.
	submissionCounter = nullptr;
	if (const auto getCounter = DxvkExports::Get().getSubmissionCounter; getCounter && FAILED(getCounter(device, &submissionCounter)))
		submissionCounter = nullptr;
	logger::info("[Profiler] DXVK submission counter {}", submissionCounter ? "found: split timers are flagged" : "unavailable");

	writeFrame = 0;
	readFrame = 0;
	frameSkipped = false;
	lastLoggedFrame = 0;
	initialized = true;
}

void Profiler::Release()
{
	for (auto& frame : frames) {
		frame.disjoint = nullptr;
		frame.timers.clear();
		frame.activeCount = 0;
		frame.skipped = {};
		frame.overflowed = false;
		frame.inFlight = false;
	}
	pendingSkipped = {};
	cpuSkipped = {};
	closedCpuSkipped.clear();
	results.clear();
	knownTimers.clear();
	knownTimerIndex.clear();
	collectedFrames = 0;
	totalTimeMs = 0.0f;
	cpuTotalTimeMs = 0.0f;
	cpuFrame.clear();
	closedCpuFrames.clear();
	initialized = false;
	frameActive = false;
	context = nullptr;
}

void Profiler::BeginFrame()
{
	if (!initialized || frameActive || !IsActive())
		return;

	CollectResults();

	frameActive = true;
	passOpen = false;
	if (!d3d11Ranges) {
		frameSkipped = false;
		cpuSkipped.count = 0;
		std::swap(cpuSkipped, pendingSkipped);
		return;
	}
	auto& frame = frames[writeFrame];
	// Every slot still holds a frame the GPU has not finished: leave this one untimed rather than restart a
	// pending disjoint query, which would never let that slot complete.
	frameSkipped = frame.inFlight;
	if (frameSkipped) {
		// An untimed frame has no samples for its marks to correct.
		pendingSkipped.count = 0;
		return;
	}
	frame.activeCount = 0;
	frame.overflowed = false;
	frame.skipped.count = 0;
	std::swap(frame.skipped, pendingSkipped);
	frame.inFlight = true;
	context->Begin(frame.disjoint.get());
}

void Profiler::BeginPass(std::string_view name)
{
	if (!initialized)
		return;

	if (!frameActive)
		BeginFrame();

	if (frameActive && !d3d11Ranges) {
		cpuRangeName.assign(name);
		QueryPerformanceCounter(&cpuRangeBegin);
		passOpen = true;
	} else if (frameActive && !frameSkipped) {
		auto& frame = frames[writeFrame];
		if (frame.activeCount < kMaxTimers) {
			auto& timer = frame.timers[frame.activeCount];
			timer.name.assign(name);
			context->End(timer.begin.get());
			QueryPerformanceCounter(&timer.cpuBegin);
			timer.submissionAtBegin = submissionCounter ? *submissionCounter : 0;
			passOpen = true;
		} else {
			frame.overflowed = true;
		}
	}

	if (beginPerfEvent)
		beginPerfEvent(name);
}

void Profiler::EndPass()
{
	if (!initialized)
		return;

	if (frameActive && !d3d11Ranges) {
		if (std::exchange(passOpen, false)) {
			LARGE_INTEGER cpuEnd;
			QueryPerformanceCounter(&cpuEnd);
			cpuFrame[cpuRangeName] += static_cast<float>(static_cast<double>(cpuEnd.QuadPart - cpuRangeBegin.QuadPart) * cpuTicksToMs);
		}
	} else if (frameActive && !frameSkipped) {
		auto& frame = frames[writeFrame];
		if (frame.activeCount < kMaxTimers && std::exchange(passOpen, false)) {
			auto& timer = frame.timers[frame.activeCount];

			LARGE_INTEGER cpuEnd;
			QueryPerformanceCounter(&cpuEnd);
			timer.cpuMs = static_cast<float>(static_cast<double>(cpuEnd.QuadPart - timer.cpuBegin.QuadPart) * cpuTicksToMs);

			context->End(timer.end.get());
			timer.split = submissionCounter && *submissionCounter != timer.submissionAtBegin;
			frame.activeCount++;
		}
	}

	if (endPerfEvent)
		endPerfEvent({});
}

void Profiler::MarkPassSkipped(std::string_view name)
{
	if (!initialized || !IsActive())
		return;
	if (!frameActive)
		pendingSkipped.Add(name);
	else if (!d3d11Ranges)
		cpuSkipped.Add(name);
	else if (!frameSkipped)
		frames[writeFrame].skipped.Add(name);
}

void Profiler::SkipMarks::Add(std::string_view name)
{
	const auto live = std::span(names).first(count);
	if (std::ranges::find(live, name) != live.end())
		return;
	if (count < names.size())
		names[count].assign(name);
	else
		names.emplace_back(name);
	count++;
}

void Profiler::PushSkipSamples(const SkipMarks& a_marks, const std::function<bool(const std::string&)>& a_ran)
{
	for (const auto& name : std::span(a_marks.names).first(a_marks.count)) {
		auto it = knownTimerIndex.find(name);
		// A render graph pass's samples arrive late and in bursts, so one still waiting means it ran.
		if (it == knownTimerIndex.end() || a_ran(name) || ExternalPending(name))
			continue;
		// lastSampleFrame stays, so a pass that is always skipped still retires.
		auto& known = knownTimers[it->second];
		known.gpu.PushSample(0.0f);
		known.cpu.PushSample(0.0f);
	}
}

bool Profiler::ExternalPending(const std::string& a_name) const
{
	return std::ranges::any_of(pendingExternal, [&](const auto& a_frame) { return a_frame.second.contains(a_name); });
}

void Profiler::AddExternalSample(std::string_view a_name, float a_gpuMs, uint64_t a_frame)
{
	// Nothing collects the samples while timing is off.
	if (!initialized || !IsActive())
		return;
	pendingExternal[a_frame][std::string(a_name)] += a_gpuMs;
}

void Profiler::EndFrame()
{
	// Before the early returns so it ticks while GPU queries are off.
	LARGE_INTEGER now;
	QueryPerformanceCounter(&now);
	if (lastFrameTicks != 0)
		frameHistory.PushSample(static_cast<float>(static_cast<double>(now.QuadPart - lastFrameTicks) * cpuTicksToMs));
	lastFrameTicks = now.QuadPart;

	if (!initialized)
		return;

	// Marks no frame took belong to a frame that recorded nothing.
	pendingSkipped.count = 0;
	frameCounter.fetch_add(1, std::memory_order_relaxed);

	if (frameActive) {
		frameActive = false;
		passOpen = false;
		if (!d3d11Ranges) {
			// The frame's CPU times, for the next collection: one sample per frame, never a sum of frames.
			closedCpuFrames.push_back(std::exchange(cpuFrame, {}));
			closedCpuSkipped.push_back(cpuSkipped);
			cpuSkipped.count = 0;
		} else if (!std::exchange(frameSkipped, false)) {
			context->End(frames[writeFrame].disjoint.get());
			writeFrame = (writeFrame + 1) % kFrameRing;
		}
	}
	// The next frame begins now, not at its first range: a frame without ranges (native mode runs some of CS's ranges every other
	// frame) still collects the render graph's times and takes its skip marks.
	BeginFrame();
}

bool Profiler::CollectFrame(FrameQueries& frame, std::unordered_map<std::string, std::pair<float, float>>& activeTimers)
{
	D3D11_QUERY_DATA_TIMESTAMP_DISJOINT disjointData{};
	if (context->GetData(frame.disjoint.get(), &disjointData, sizeof(disjointData), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK)
		return false;

	frame.inFlight = false;
	collectedFrames++;
	activeTimers.clear();

	// A skip needs no GPU timing, so it counts on disjoint frames too. A pass that began this frame ran, timed or not.
	if (!frame.overflowed) {
		const auto ran = std::span(frame.timers).first(frame.activeCount);
		PushSkipSamples(frame.skipped, [&](const std::string& a_name) {
			return std::ranges::any_of(ran, [&](const auto& timer) { return timer.name == a_name; });
		});
	}

	if (disjointData.Disjoint)
		return true;

	const double ticksToMs = 1000.0 / static_cast<double>(disjointData.Frequency);
	for (uint32_t i = 0; i < frame.activeCount; i++) {
		auto& timer = frame.timers[i];
		UINT64 tsBegin = 0, tsEnd = 0;

		if (context->GetData(timer.begin.get(), &tsBegin, sizeof(tsBegin), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK)
			continue;
		if (context->GetData(timer.end.get(), &tsEnd, sizeof(tsEnd), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK)
			continue;

		float ms = static_cast<float>(static_cast<double>(tsEnd - tsBegin) * ticksToMs);
		auto& entry = activeTimers[timer.name];
		entry.first += ms;
		entry.second += timer.cpuMs;

		Known(timer.name).split.PushSample(timer.split ? 1.0f : 0.0f);
	}

	// A name timed several times in one frame is one sample: its frame total.
	for (const auto& [name, times] : activeTimers) {
		auto& known = knownTimers[knownTimerIndex.at(name)];
		known.gpu.PushSample(times.first);
		known.cpu.PushSample(times.second);
		known.lastSampleFrame = frameCounter.load(std::memory_order_relaxed);
	}
	return true;
}

bool Profiler::CollectCpuFrame(std::unordered_map<std::string, std::pair<float, float>>& activeTimers)
{
	if (closedCpuFrames.empty())
		return false;
	// Each closed frame is its own sample; the last one's times are the current values.
	for (size_t i = 0; i < closedCpuFrames.size(); i++) {
		const auto& frame = closedCpuFrames[i];
		collectedFrames++;
		activeTimers.clear();
		if (i < closedCpuSkipped.size())
			PushSkipSamples(closedCpuSkipped[i], [&](const std::string& a_name) { return frame.contains(a_name); });
		for (const auto& [name, cpuMs] : frame) {
			auto& known = Known(name);
			known.cpu.PushSample(cpuMs);
			known.lastSampleFrame = frameCounter.load(std::memory_order_relaxed);
			activeTimers[name] = { 0.0f, cpuMs };
		}
	}
	closedCpuFrames.clear();
	closedCpuSkipped.clear();
	return true;
}

Profiler::KnownTimer& Profiler::Known(const std::string& a_name)
{
	auto [it, inserted] = knownTimerIndex.try_emplace(a_name, knownTimers.size());
	if (inserted) {
		KnownTimer kt;
		kt.name = a_name;
		knownTimers.push_back(std::move(kt));
	}
	return knownTimers[it->second];
}

bool Profiler::CollectExternalFrames(std::unordered_map<std::string, std::pair<float, float>>& activeTimers)
{
	if (pendingExternal.empty())
		return false;
	// A render frame settles once samples of kExternalSettleFrames later frames arrived: the GPU finishes a queue's work in order,
	// and the margin covers the sources finishing on their own schedules. The last frames before timing stops wait until it
	// resumes. Should the frame number ever run backwards, frames above it would never settle, so past kMaxExternalFrames
	// waiting frames the oldest settle regardless.
	const uint64_t newest = pendingExternal.rbegin()->first;
	bool collected = false;
	while (!pendingExternal.empty()) {
		const auto oldest = pendingExternal.begin();
		if (oldest->first + kExternalSettleFrames > newest && pendingExternal.size() <= kMaxExternalFrames)
			break;
		// The settled frame's times are the current values; an earlier settled frame's give way to them.
		activeTimers.clear();
		for (const auto& [name, gpuMs] : oldest->second) {
			auto& known = Known(name);
			known.gpu.PushSample(gpuMs);
			known.cpu.PushSample(0.0f);
			known.lastSampleFrame = frameCounter.load(std::memory_order_relaxed);
			activeTimers[name] = { gpuMs, 0.0f };
		}
		pendingExternal.erase(oldest);
		collected = true;
	}
	return collected;
}

void Profiler::CollectResults()
{
	// The last collected frame's timers (GPU, CPU), for the results' current values. The D3D11 ranges' frame and the external
	// samples' frame are each one whole render frame, though not always the same one.
	std::unordered_map<std::string, std::pair<float, float>> frameTimers;
	bool collected = false;
	if (d3d11Ranges) {
		while (frames[readFrame].inFlight && CollectFrame(frames[readFrame], frameTimers)) {
			collected = true;
			readFrame = (readFrame + 1) % kFrameRing;
		}
	} else {
		collected = CollectCpuFrame(frameTimers);
	}
	std::unordered_map<std::string, std::pair<float, float>> externalTimers;
	const bool collectedExternal = CollectExternalFrames(externalTimers);
	if (!collected && !collectedExternal)
		return;
	for (const auto& [name, times] : externalTimers) {
		auto& entry = frameTimers[name];
		entry.first += times.first;
		entry.second += times.second;
	}

	RetireStaleTimers();

	// Each row's current value: its time in the last frame collected that ran it, else its last sample.
	totalTimeMs = 0.0f;
	cpuTotalTimeMs = 0.0f;
	results.clear();
	results.reserve(knownTimers.size());
	for (const auto& known : knownTimers) {
		TimerResult result;
		result.name = known.name;
		auto it = frameTimers.find(known.name);
		if (it != frameTimers.end()) {
			result.gpuTimeMs = it->second.first;
			result.cpuTimeMs = it->second.second;
		} else {
			result.gpuTimeMs = known.gpu.lastMs;
			result.cpuTimeMs = known.cpu.lastMs;
		}
		result.valid = true;
		result.splitFraction = known.split.count ? known.split.GetAverage() : 0.0f;
		result.historyBuffer = known.gpu.history;
		result.historyHead = known.gpu.head;
		result.historyCount = known.gpu.count;
		totalTimeMs += result.gpuTimeMs;
		cpuTotalTimeMs += result.cpuTimeMs;
		results.push_back(std::move(result));
	}

	LogResultsIfRequested();
}

void Profiler::LogResultsIfRequested()
{
	// CS_PROFILER_LOG=<frames>: log the rolling averages every that many collected frames, for runs where
	// the menu cannot be read (automated validation, comparing two configurations from their logs).
	static const uint64_t interval = Switches::Number("CS_PROFILER_LOG");
	if (interval == 0 || collectedFrames - lastLoggedFrame < interval)
		return;
	lastLoggedFrame = collectedFrames;

	// The rolling GPU averages, as GetStatistics gives them to the menu. The results themselves carry only the last values.
	struct Row
	{
		const TimerResult* result;
		float avgMs;
		float p95Ms;
	};
	std::vector<Row> sorted;
	std::uint32_t gpuTimed = 0;
	for (const auto& r : results) {
		const auto it = knownTimerIndex.find(r.name);
		if (it == knownTimerIndex.end())
			continue;
		const auto& gpu = knownTimers[it->second].gpu;
		sorted.push_back({ &r, gpu.GetAverage(), gpu.GetPercentile(95.0f) });
		gpuTimed += r.gpuTimeMs > 0.0f;
	}
	std::sort(sorted.begin(), sorted.end(), [](const Row& a, const Row& b) { return a.avgMs > b.avgMs; });
	std::string line;
	for (const auto& row : sorted) {
		if (row.avgMs < 0.01f)
			continue;
		line += fmt::format(" | {} {:.2f}/p95 {:.2f}", row.result->name, row.avgMs, row.p95Ms);
		if (row.result->splitFraction > 0.0f)
			line += fmt::format(" [split {:.0f}%]", row.result->splitFraction * 100.0f);
	}
	logger::info("[Profiler] frame {} total {:.2f} ms, {} of {} timers with GPU time{}", collectedFrames, totalTimeMs, gpuTimed, results.size(), line);
}

double Profiler::QpcTicksToMs()
{
	LARGE_INTEGER freq;
	QueryPerformanceFrequency(&freq);
	return 1000.0 / static_cast<double>(freq.QuadPart);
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

std::vector<Profiler::TimerResult> Profiler::GetStatistics(std::string_view timerPrefix) const
{
	std::vector<TimerResult> snapshot;
	snapshot.reserve(results.size());
	for (const auto& live : results) {
		if (!live.name.starts_with(timerPrefix))
			continue;
		auto it = knownTimerIndex.find(live.name);
		if (it == knownTimerIndex.end())
			continue;
		const auto& known = knownTimers[it->second];
		auto result = live;
		result.avgMs = known.gpu.GetAverage();
		result.p95Ms = known.gpu.GetPercentile(95.0f);
		result.p99Ms = known.gpu.GetPercentile(99.0f);
		result.cpuAvgMs = known.cpu.GetAverage();
		result.cpuP95Ms = known.cpu.GetPercentile(95.0f);
		result.cpuP99Ms = known.cpu.GetPercentile(99.0f);
		snapshot.push_back(std::move(result));
	}
	return snapshot;
}

void Profiler::RetireStaleTimers()
{
	const size_t before = knownTimers.size();
	std::erase_if(knownTimers, [this](const KnownTimer& known) {
		return frameCounter.load(std::memory_order_relaxed) - known.lastSampleFrame >= kTimerRetireFrames;
	});
	if (knownTimers.size() != before)
		RebuildTimerIndex();
}

void Profiler::RebuildTimerIndex()
{
	knownTimerIndex.clear();
	for (size_t i = 0; i < knownTimers.size(); i++)
		knownTimerIndex[knownTimers[i].name] = i;
}
