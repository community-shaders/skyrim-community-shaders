#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

// The main thread's stack, read by the hang watchdog's thread: once for its log, and every few milliseconds of a long update while a
// diagnostic capture asks for it. The main thread is stopped only while its stack is copied. The thread that presents is read the same way while a present is slow (History/PresentHistory.h).

namespace Diagnostics::MainThreadStacks
{
	/** @brief A thread whose stack another thread can read. */
	struct ThreadStack
	{
		std::uint32_t thread = 0;
		std::uintptr_t low = 0, high = 0;  // its stack's limits

		static ThreadStack Mine();
		/** @brief Another thread: its return addresses, innermost first; none, and why in a_error, when it cannot be read. */
		std::vector<std::uintptr_t> Sample(std::string& a_error) const;
	};

	/** @brief The stack at one moment of a long update. */
	struct Sample
	{
		std::int64_t at;            // QueryPerformanceCounter
		std::uint64_t sinceBeatMs;  // since the last Main::DrawFrame
		std::size_t count;
		std::array<std::uintptr_t, 48> frames;  // count of them, innermost first
	};

	/** @brief One capture's samples. The watchdog's thread adds rows, and any thread may read those counted so far. */
	class Samples
	{
	public:
		std::span<const Sample> Rows() const { return { rows.get(), count.load(std::memory_order_acquire) }; }

		/** @brief The watchdog's thread: the next row to fill, or null when all are used. Added makes it readable. */
		Sample* Next()
		{
			const auto next = count.load(std::memory_order_relaxed);
			return next < kMost ? &rows[next] : nullptr;
		}
		void Added() { count.fetch_add(1, std::memory_order_release); }

	private:
		static constexpr std::size_t kMost = 2000;
		std::unique_ptr<Sample[]> rows = std::make_unique_for_overwrite<Sample[]>(kMost);
		std::atomic<std::size_t> count{ 0 };
	};

	/** @brief An update is long when Main::DrawFrame has not come for this long: twice the 60 Hz step. */
	inline constexpr std::uint64_t kSlowUpdateMs = 35;

	/** @brief Any thread: from now on long updates are sampled into the result, until End or the next Begin. */
	std::shared_ptr<const Samples> Begin();
	void End() noexcept;

	/** @brief The main thread, before the first sample. */
	void SetMainThread();
	/** @brief SetMainThread's thread. */
	std::uint32_t MainThread();

	/** @brief The watchdog's thread: the main thread's return addresses, innermost first; none, and why in a_error, when it cannot be read. */
	std::vector<std::uintptr_t> SampleOnce(std::string& a_error);

	/** @brief The watchdog's thread: waits, and samples long updates and slow presents meanwhile. a_lastUpdate: Util::AwakeMs of the last update, 0 before the first. */
	void WaitAndSample(std::uint64_t a_ms, const std::atomic<std::uint64_t>& a_lastUpdate);
}
