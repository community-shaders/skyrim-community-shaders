#include "Utils/FrameTiming.h"

#include <array>
#include <atomic>
#include <intrin.h>

namespace FrameTiming
{
	namespace
	{
		// A power of two. The reader drains it every render frame.
		constexpr std::size_t kRing = 1024;
		constexpr std::size_t kThreads = static_cast<std::size_t>(Thread::Count);

		struct State
		{
			std::array<std::atomic<std::int64_t>, kRing> presents{};
			std::atomic<std::uint64_t> written{ 0 };
			std::uint64_t read = 0;
			std::int64_t lastPresent = 0;
			double qpcToMs = 0.0;
			double waitMs = 0.0;
			double totalWaitMs = 0.0;

			std::array<std::atomic<HANDLE>, kThreads> handles{};
			std::array<std::atomic<DWORD>, kThreads> ids{};

			std::atomic<std::uint64_t> passes{ 0 };
			std::atomic<std::uint64_t> laneSteps{ 0 };
		};

		State& Get()
		{
			static State state;
			return state;
		}

		/** @brief ms per TSC tick, measured once against QPC over 20 ms. QueryThreadCycleTime counts at the TSC's rate. */
		double TscToMs()
		{
			static const double rate = [] {
				LARGE_INTEGER f, a, b;
				QueryPerformanceFrequency(&f);
				QueryPerformanceCounter(&a);
				const auto t0 = __rdtsc();
				do
					QueryPerformanceCounter(&b);
				while (static_cast<double>(b.QuadPart - a.QuadPart) / static_cast<double>(f.QuadPart) < 0.02);
				const auto t1 = __rdtsc();
				const double ms = static_cast<double>(b.QuadPart - a.QuadPart) * 1000.0 / static_cast<double>(f.QuadPart);
				return ms / static_cast<double>(t1 - t0);
			}();
			return rate;
		}
	}

	void RegisterThread(Thread a_thread)
	{
		auto& s = Get();
		const auto index = static_cast<std::size_t>(a_thread);
		const DWORD id = ::GetCurrentThreadId();
		if (s.ids[index].load(std::memory_order_relaxed) == id)
			return;
		const HANDLE handle = ::OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, id);
		if (!handle)
			return;
		s.ids[index].store(id, std::memory_order_relaxed);
		// The old handle stays open: a role changes thread a few times a session at most (a restarted render thread).
		s.handles[index].store(handle, std::memory_order_release);
		// Profilers outside the game (cs-test's [profile] section) pick the thread out by this id.
		static constexpr std::array<const char*, static_cast<std::size_t>(Thread::Count)> kNames{ "main", "render", "submit" };
		logger::info("[FrameTiming] {} thread: {}", kNames[index], id);
	}

	bool SameThread(Thread a_a, Thread a_b)
	{
		auto& s = Get();
		const DWORD a = s.ids[static_cast<std::size_t>(a_a)].load(std::memory_order_relaxed);
		return a != 0 && a == s.ids[static_cast<std::size_t>(a_b)].load(std::memory_order_relaxed);
	}

	void OnPresented()
	{
		LARGE_INTEGER now;
		QueryPerformanceCounter(&now);
		auto& s = Get();
		const auto slot = s.written.load(std::memory_order_relaxed);
		s.presents[slot % kRing].store(now.QuadPart, std::memory_order_relaxed);
		s.written.store(slot + 1, std::memory_order_release);
	}

	bool Stamping()
	{
		return Get().written.load(std::memory_order_acquire) != 0;
	}

	void AddWaitMs(double a_ms)
	{
		Get().waitMs += a_ms;
		Get().totalWaitMs += a_ms;
	}

	double TotalWaitMs()
	{
		return Get().totalWaitMs;
	}

	double TakeWaitMs()
	{
		return std::exchange(Get().waitMs, 0.0);
	}

	void OnMainPass(bool a_laneStep)
	{
		RegisterThread(Thread::Main);
		auto& s = Get();
		s.passes.fetch_add(1, std::memory_order_relaxed);
		if (a_laneStep)
			s.laneSteps.fetch_add(1, std::memory_order_relaxed);
	}

	std::size_t TakePresentIntervals(std::span<float> a_out)
	{
		auto& s = Get();
		if (s.qpcToMs == 0.0) {
			LARGE_INTEGER f;
			QueryPerformanceFrequency(&f);
			s.qpcToMs = 1000.0 / static_cast<double>(f.QuadPart);
		}
		const auto written = s.written.load(std::memory_order_acquire);
		// Keep the newest a_out.size() presents of a longer burst.
		const std::uint64_t keep = (std::min<std::uint64_t>)(kRing, a_out.size() + 1);
		if (written - s.read > keep) {
			s.read = written - keep;
			s.lastPresent = 0;
		}
		std::size_t count = 0;
		for (; s.read < written; ++s.read) {
			const auto t = s.presents[s.read % kRing].load(std::memory_order_relaxed);
			if (s.lastPresent != 0 && t > s.lastPresent && count < a_out.size())
				a_out[count++] = static_cast<float>(static_cast<double>(t - s.lastPresent) * s.qpcToMs);
			s.lastPresent = t;
		}
		return count;
	}

	double ThreadCpuMs(Thread a_thread)
	{
		const HANDLE handle = Get().handles[static_cast<std::size_t>(a_thread)].load(std::memory_order_acquire);
		ULONG64 cycles = 0;
		if (!handle || !::QueryThreadCycleTime(handle, &cycles))
			return 0.0;
		return static_cast<double>(cycles) * TscToMs();
	}

	PassCounts Passes()
	{
		auto& s = Get();
		return { s.passes.load(std::memory_order_relaxed), s.laneSteps.load(std::memory_order_relaxed) };
	}
}
