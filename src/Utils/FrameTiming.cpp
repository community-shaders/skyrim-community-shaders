#include "Utils/FrameTiming.h"

#include "Utils/Clocks.h"

#include <array>
#include <atomic>

namespace FrameTiming
{
	namespace
	{
		// Many times what a reader asks for at once, so that no stamp is overwritten while it is read.
		constexpr std::size_t kRing = 1024;
		constexpr std::size_t kThreads = static_cast<std::size_t>(Thread::Count);

		/** @brief QPC stamps from one producer thread, read as intervals by one reader. */
		struct Stamps
		{
			std::array<std::atomic<std::int64_t>, kRing> times{};
			std::atomic<std::uint64_t> written{ 0 };
			std::uint64_t read = 0;  // the reader's
			std::int64_t last = 0;   // the reader's

			void Stamp()
			{
				const auto now = Util::ClockTicks();
				const auto slot = written.load(std::memory_order_relaxed);
				times[slot % kRing].store(now, std::memory_order_relaxed);
				written.store(slot + 1, std::memory_order_release);
			}

			std::size_t TakeIntervals(std::span<float> a_out)
			{
				const auto end = written.load(std::memory_order_acquire);
				// The interval of the first stamp kept needs the stamp before it.
				const std::uint64_t keep = (std::min<std::uint64_t>)(kRing, a_out.size() + 1);
				const auto unread = end - read;
				if (unread > kRing || unread + (last != 0 ? 1 : 0) > a_out.size() + 1) {
					read = end - keep;
					last = 0;
				}
				std::size_t count = 0;
				for (; read < end; ++read) {
					const auto t = times[read % kRing].load(std::memory_order_relaxed);
					if (last != 0 && t > last && count < a_out.size())
						a_out[count++] = static_cast<float>(Util::TicksToMs(t - last));
					last = t;
				}
				return count;
			}
		};

		struct State
		{
			Stamps presents;
			Stamps updates;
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
	}

	void RegisterThread(Thread a_thread)
	{
		auto& s = Get();
		const auto index = static_cast<std::size_t>(a_thread);
		const DWORD id = ::GetCurrentThreadId();
		if (s.ids[index].load(std::memory_order_relaxed) == id)
			return;
		// One handle a thread, kept open: the render role goes back and forth between threads with the menus and loading screens.
		static thread_local const HANDLE handle = ::OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, id);
		if (!handle)
			return;
		s.ids[index].store(id, std::memory_order_relaxed);
		s.handles[index].store(handle, std::memory_order_release);
		// Profilers outside the game pick the thread out by this id.
		static constexpr std::array<const char*, kThreads> kNames{ "main", "render", "submit" };
		logger::info("[FrameTiming] {} thread: {}", kNames[index], id);
	}

	namespace
	{
		/** @brief The role's system thread id, 0 before the thread registered. */
		std::uint32_t ThreadId(Thread a_thread) { return Get().ids[static_cast<std::size_t>(a_thread)].load(std::memory_order_relaxed); }
	}

	bool SameThread(Thread a_a, Thread a_b)
	{
		const auto a = ThreadId(a_a);
		return a != 0 && a == ThreadId(a_b);
	}

	void OnPresented()
	{
		Get().presents.Stamp();
	}

	bool Stamping()
	{
		return Get().presents.written.load(std::memory_order_acquire) != 0;
	}

	void AddWaitMs(double a_ms)
	{
		Get().totalWaitMs += a_ms;
	}

	double TotalWaitMs()
	{
		return Get().totalWaitMs;
	}

	void OnMainPass(bool a_laneStep)
	{
		RegisterThread(Thread::Main);
		auto& s = Get();
		s.passes.fetch_add(1, std::memory_order_relaxed);
		if (a_laneStep)
			s.laneSteps.fetch_add(1, std::memory_order_relaxed);
		s.updates.Stamp();
	}

	std::size_t TakePresentIntervals(std::span<float> a_out)
	{
		return Get().presents.TakeIntervals(a_out);
	}

	std::size_t TakeUpdateIntervals(std::span<float> a_out)
	{
		return Get().updates.TakeIntervals(a_out);
	}

	double ThreadCpuMs(Thread a_thread)
	{
		const HANDLE handle = Get().handles[static_cast<std::size_t>(a_thread)].load(std::memory_order_acquire);
		ULONG64 cycles = 0;
		if (!handle || !::QueryThreadCycleTime(handle, &cycles))
			return 0.0;
		return Util::CyclesToMs(static_cast<std::int64_t>(cycles));
	}

	PassCounts Passes()
	{
		auto& s = Get();
		return { s.passes.load(std::memory_order_relaxed), s.laneSteps.load(std::memory_order_relaxed) };
	}
}
