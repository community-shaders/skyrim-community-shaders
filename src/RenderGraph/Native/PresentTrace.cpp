#include "RenderGraph/Native/PresentTrace.h"

#include "GameExit.h"
#include "Utils/Clocks.h"
#include "Utils/Switches.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <fstream>
#include <mutex>
#include <thread>

namespace RenderGraph::Engine::Native::PresentTrace
{
	namespace
	{
		constexpr double kMsPerNs = 1.0e-6;
		// Ten seconds at 400 presents a second. A faster game's summary leaves the rest out.
		constexpr std::size_t kSummary = 4000;
		constexpr std::size_t kMostRows = 400'000;

		thread_local Frame t_frame;

		// Presenting thread.
		std::int64_t g_lastNs = 0;
		std::vector<float> g_intervals;
		double g_longestAcquireMs = 0.0;
		std::uint32_t g_longAcquires = 0;

		struct Row
		{
			Frame frame;
			std::int64_t presentedNs = 0;
			float intervalMs = 0.0f, acquireMs = 0.0f, callMs = 0.0f;
			std::atomic<std::int64_t> gpuEndNs{ 0 };
		};

		void WriteAtExit();

		/** @brief Only with CS_PRESENT_TRACE=1. Its thread waits for each present's copy, so that no thread of the game's does. */
		struct Trace
		{
			struct Copy
			{
				rhi::Timeline timeline;
				std::uint64_t value = 0;
				Row* row = nullptr;
			};
			std::deque<Row> rows;  // a row's address stays
			std::mutex mutex;
			std::condition_variable asked;
			std::deque<Copy> copies;
			std::vector<std::pair<std::string, std::int64_t>> marks;

			Trace()
			{
				std::thread([this] { Follow(); }).detach();
				GameExit::OnExit(&WriteAtExit);
				logger::info("[Pacing] every present is traced (present-trace.csv)");
			}

			void Follow()
			{
				::SetThreadDescription(::GetCurrentThread(), L"CS present trace");
				for (;;) {
					Copy copy;
					{
						std::unique_lock lock(mutex);
						asked.wait(lock, [this] { return !copies.empty(); });
						copy = copies.front();
						copies.pop_front();
					}
					if (copy.timeline.HostWait(copy.value) != rhi::Result::Ok)
						return;
					copy.row->gpuEndNs.store(Util::ClockNs(), std::memory_order_release);
				}
			}

			void Write()
			{
				const auto directory = logger::log_directory().value_or(std::filesystem::path{});
				// At exit another thread may have ended with the lock held.
				const std::unique_lock lock(mutex, std::try_to_lock);
				if (!lock || rows.empty())
					return;
				std::ofstream out(directory / "present-trace.csv");
				const auto first = rows.front().presentedNs;
				const auto ms = [&](std::int64_t a_ns) { return static_cast<double>(a_ns - first) * kMsPerNs; };
				for (const auto& [name, at] : marks)
					out << fmt::format("#mark,{},{:.3f}\n", name, ms(at));
				out << "t_ms,interval_ms,pacer,acquire_ms,present_ms,gpu_wait_ms,limiter_sleep_ms,reflex_sleep_ms,moved_sleep_ms,end_wait_ms,start_ms,delay_ms\n";
				for (const auto& row : rows) {
					const auto& f = row.frame;
					const auto end = row.gpuEndNs.load(std::memory_order_acquire);
					out << fmt::format("{:.3f},{:.3f},{},{:.3f},{:.3f},{:.3f},{:.3f},{:.3f},{:.3f},{:.3f},{:.3f},{:.3f}\n", ms(row.presentedNs), row.intervalMs, Name(f.pacer), row.acquireMs,
						row.callMs, f.gpuWaitMs, f.limiterSleepMs, f.reflexSleepMs, f.movedSleepMs, f.endWaitMs, f.startNs ? ms(f.startNs) : 0.0,
						f.startNs && end ? static_cast<double>(end - f.startNs) * kMsPerNs : 0.0);
				}
				out.close();
				if (out)
					logger::info("[Pacing] present-trace.csv: {} presents", rows.size());
				else
					logger::warn("[Pacing] present-trace.csv could not be written");
			}
		};

		Trace& GetTrace()
		{
			// Never destroyed: its thread runs until the process ends.
			static Trace& trace = *new Trace;
			return trace;
		}

		void WriteAtExit() { GetTrace().Write(); }
	}

	const char* Name(Pacer a_pacer)
	{
		static constexpr std::array<const char*, 4> kNames{ "none", "limiter", "reflex", "end-wait" };
		return kNames[static_cast<std::size_t>(a_pacer)];
	}

	bool On()
	{
		static const bool s_on = Switches::On("CS_PRESENT_TRACE");
		return s_on;
	}

	Frame& Current() { return t_frame; }

	Frame Take() { return std::exchange(t_frame, {}); }

	void OnPresent(const Frame& a_frame, std::int64_t a_presentedNs, double a_acquireMs, double a_callMs, const rhi::Timeline& a_timeline, std::uint64_t a_copy)
	{
		const auto last = std::exchange(g_lastNs, a_presentedNs);
		const float interval = last ? static_cast<float>(static_cast<double>(a_presentedNs - last) * kMsPerNs) : 0.0f;
		if (last && g_intervals.size() < kSummary) {
			if (g_intervals.capacity() < kSummary)
				g_intervals.reserve(kSummary);
			g_intervals.push_back(interval);
		}
		g_longestAcquireMs = (std::max)(g_longestAcquireMs, a_acquireMs);
		if (a_acquireMs > 2.0)
			++g_longAcquires;
		if (!On())
			return;
		auto& trace = GetTrace();
		std::scoped_lock lock(trace.mutex);
		if (trace.rows.size() >= kMostRows)
			return;
		auto& row = trace.rows.emplace_back();
		row.frame = a_frame;
		row.presentedNs = a_presentedNs;
		row.intervalMs = interval;
		row.acquireMs = static_cast<float>(a_acquireMs);
		row.callMs = static_cast<float>(a_callMs);
		trace.copies.push_back({ a_timeline, a_copy, &row });
		trace.asked.notify_one();
	}

	std::string TakeSummary()
	{
		if (g_intervals.size() < 2)
			return "no intervals";
		std::ranges::sort(g_intervals);
		const auto at = [&](double a_share) { return g_intervals[static_cast<std::size_t>(a_share * static_cast<double>(g_intervals.size() - 1))]; };
		const float median = at(0.5);
		const auto late = std::ranges::count_if(g_intervals, [&](float a_ms) { return a_ms > 1.5f * median; });
		const auto early = std::ranges::count_if(g_intervals, [&](float a_ms) { return a_ms < 0.5f * median; });
		auto text = fmt::format("present to present {:.2f} ms (1% {:.2f}, 99% {:.2f}, longest {:.2f}), {} late and {} early; image waits over 2 ms: {}, longest {:.2f} ms", median, at(0.01), at(0.99),
			g_intervals.back(), late, early, g_longAcquires, g_longestAcquireMs);
		g_intervals.clear();
		g_longestAcquireMs = 0.0;
		g_longAcquires = 0;
		return text;
	}

	void Mark(const std::string& a_name)
	{
		if (!On())
			return;
		auto& trace = GetTrace();
		std::scoped_lock lock(trace.mutex);
		trace.marks.emplace_back(a_name, Util::ClockNs());
	}
}
