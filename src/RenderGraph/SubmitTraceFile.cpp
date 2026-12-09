#include "RenderGraph/SubmitTraceFile.h"

#include "Utils/Switches.h"

#include <rhi.h>

#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

namespace RenderGraph::SubmitTraceFile
{
	namespace
	{
		struct State
		{
			std::mutex lock;
			std::FILE* file = nullptr;
			bool opened = false;
			bool periodWritten = false;
			std::size_t timelinesWritten = 0;
		};

		State& Get()
		{
			static State state;
			return state;
		}

		void WritePoints(std::FILE* a_file, const std::vector<rhi::submittrace::Point>& a_points)
		{
			for (std::size_t i = 0; i < a_points.size(); ++i)
				std::fprintf(a_file, "%s%u:%llu", i ? ";" : "", a_points[i].timeline, static_cast<unsigned long long>(a_points[i].value));
		}
	}

	void Drain()
	{
		auto& state = Get();
		std::lock_guard guard(state.lock);
		if (!state.opened) {
			state.opened = true;
			const auto path = Switches::Value("CS_SUBMIT_TRACE");
			if (path.empty() || !rhi::submittrace::Enabled())
				return;
			state.file = std::fopen(path.c_str(), "w");
			if (!state.file) {
				logger::error("[ORG] CS_SUBMIT_TRACE: '{}' could not be opened; the submission trace is not written", path);
				return;
			}
			logger::info("[ORG] CS_SUBMIT_TRACE: writing BasicRHI's submission trace to '{}'", path);
		}
		if (!state.file)
			return;

		std::vector<rhi::submittrace::Record> records;
		std::vector<rhi::submittrace::Calibration> calibrations;
		std::vector<rhi::submittrace::GpuTime> gpuTimes;
		double period = 0.0;
		rhi::submittrace::Take(records, calibrations, gpuTimes, period);
		auto* file = state.file;

		if (!state.periodWritten && period > 0.0) {
			LARGE_INTEGER frequency{};
			QueryPerformanceFrequency(&frequency);
			std::fprintf(file, "P|%.9f|%lld\n", period, static_cast<long long>(frequency.QuadPart));
			state.periodWritten = true;
		}
		if (const auto names = rhi::submittrace::TimelineNames(); names.size() != state.timelinesWritten) {
			for (const auto& [index, name] : names)
				std::fprintf(file, "T|%u|%s\n", index, name.c_str());
			state.timelinesWritten = names.size();
		}
		for (const auto& record : records) {
			std::fprintf(file, "R|%llu|%u|%u|%u|%u|%lld|%lld|", static_cast<unsigned long long>(record.serial), static_cast<unsigned>(record.kind), record.queueFamily,
				record.queueKind, record.thread, static_cast<long long>(record.cpuBegin), static_cast<long long>(record.cpuEnd));
			for (std::size_t i = 0; i < record.names.size(); ++i)
				std::fprintf(file, "%s%s", i ? ";" : "", record.names[i].c_str());
			std::fputc('|', file);
			WritePoints(file, record.waits);
			std::fputc('|', file);
			WritePoints(file, record.signals);
			std::fputc('|', file);
			for (std::size_t i = 0; i < record.labels.size(); ++i)
				std::fprintf(file, "%s%s", i ? ";" : "", record.labels[i].c_str());
			std::fputc('|', file);
			for (std::size_t i = 0; i < record.counts.size(); ++i) {
				const auto& c = record.counts[i];
				std::fprintf(file, "%s%llu/%llu/%llu/%llu/%llu/%llu", i ? ";" : "", static_cast<unsigned long long>(c.draws),
					static_cast<unsigned long long>(c.dispatches), static_cast<unsigned long long>(c.copies), static_cast<unsigned long long>(c.passBegins),
					static_cast<unsigned long long>(c.barrierCalls), static_cast<unsigned long long>(c.imageBarriers));
			}
			std::fputc('\n', file);
		}
		for (const auto& time : gpuTimes) {
			std::fprintf(file, "G|%llu|%llu|%llu|", static_cast<unsigned long long>(time.serial), static_cast<unsigned long long>(time.begin),
				static_cast<unsigned long long>(time.end));
			for (std::size_t i = 0; i < time.marks.size(); ++i)
				std::fprintf(file, "%s%llu", i ? ";" : "", static_cast<unsigned long long>(time.marks[i]));
			std::fputc('\n', file);
		}
		for (const auto& sample : calibrations)
			std::fprintf(file, "C|%llu|%lld|%llu\n", static_cast<unsigned long long>(sample.gpu), static_cast<long long>(sample.cpu),
				static_cast<unsigned long long>(sample.deviation));
		LARGE_INTEGER now{};
		QueryPerformanceCounter(&now);
		std::fprintf(file, "F|%lld\n", static_cast<long long>(now.QuadPart));
		std::fflush(file);
	}
}
