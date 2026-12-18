#include "RenderGraph/Engine/Native/FreeSlice.h"

#include "RenderGraph/Engine/Native/Native.h"
#include "Utils/MenuState.h"
#include "Utils/Switches.h"
#include "Vram/Target.h"

#include <rhi.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace RenderGraph::Engine::Native::FreeSlice
{
	namespace
	{
		using Clock = std::chrono::steady_clock;
		constexpr double kMiB = 1024.0 * 1024.0;

		// A predicted wait shorter than this leaves no slack worth using: Floor then.
		constexpr double kNoSlackMs = 0.5;
		// Slack's budget stays this far under the predicted wait: at least kMinMarginMs, or kMarginShare of it.
		constexpr double kMinMarginMs = 0.25;
		constexpr double kMarginShare = 0.2;
		// A limiter's sleep is exact: its slice ends this much before it, so the sleep's own timer still has room.
		constexpr double kLimiterMarginMs = 0.25;
		// After a present the render thread did not make: a menu's or a loading screen's thread, where a hitch is not seen.
		constexpr double kUnroutedMs = 2.0;
		// Force: the queue holds this much, this many entries, or its oldest entry is ForcePresents() presents old.
		constexpr std::uint64_t kForceBytes = 128ull << 20;
		constexpr std::uint32_t kForceCount = 64;
		// Drain: this many entries or this much memory (kDrainBytes or kDrainBudgetShare of the budget, the larger).
		// Vulkan's allocation count limit (4096 on NVIDIA) counts queued entries too.
		constexpr std::uint32_t kDrainCount = 256;
		constexpr std::uint64_t kDrainBytes = 512ull << 20;
		constexpr double kDrainBudgetShare = 0.04;
		// One free slower than this marks its size bucket: from then on that size goes only at Force, Drain or after an unrouted present.
		constexpr double kWatchdogMs = 20.0;
		// An overrun shorter than this is noise in the counts.
		constexpr double kOverrunNoiseMs = 0.05;
		constexpr std::uint64_t kStatsPresents = 600;

		double FloorMs()
		{
			static const double s_ms = [] {
				const std::string value = Switches::Value("CS_FREE_SLICE_MIN_MS");
				const double ms = value.empty() ? 0.0 : std::strtod(value.c_str(), nullptr);
				return ms > 0.0 ? ms : 0.25;
			}();
			return s_ms;
		}

		/**
		 * @brief CS_FREE_SLICE_WORKER_MB (test switch, default 0 = off): frees of this many MiB or more go to a worker thread
		 * instead of the render thread's slices. Off by default: frees belong in the render thread's budgeted slices, and on
		 * NVIDIA a free takes a driver lock that recording on other threads needs, so a free elsewhere moves the stall there.
		 */
		std::uint64_t WorkerBytes()
		{
			static const std::uint64_t s_bytes = Switches::Number("CS_FREE_SLICE_WORKER_MB", 0) << 20;
			return s_bytes;
		}

		std::uint64_t ForcePresents()
		{
			static const std::uint64_t s_presents = (std::max)(Switches::Number("CS_FREE_SLICE_FORCE_PRESENTS", 60), std::uint64_t{ 1 });
			return s_presents;
		}

		enum class Level : std::uint8_t
		{
			Slack,
			Floor,
			Force,
			Drain,
			Count
		};
		constexpr const char* kLevelNames[] = { "slack", "floor", "force", "drain" };
		constexpr const char* kWindowNames[] = { "pace", "limiter", "unrouted", "present", "present wait", "reflex", "inactive" };
		static_assert(std::size(kWindowNames) == static_cast<std::size_t>(Window::Count));

		/** @brief The last 64 would-be waits of a window; Low() is their 20th percentile. */
		struct WaitHistory
		{
			std::array<float, 64> ms{};
			std::uint32_t count = 0;
			std::uint32_t next = 0;

			void Add(double a_ms)
			{
				ms[next] = static_cast<float>(a_ms);
				next = (next + 1) % ms.size();
				count = (std::min)(count + 1, static_cast<std::uint32_t>(ms.size()));
			}

			void Reset()
			{
				count = 0;
				next = 0;
			}

			// Until 8 frames are known, no prediction: Floor.
			double Low() const
			{
				if (count < 8)
					return 0.0;
				std::array<float, 64> copy = ms;
				const auto at = copy.begin() + count / 5;
				std::nth_element(copy.begin(), at, copy.begin() + count);
				return *at;
			}
		};

		/** @brief Measured ms per free by size: an average per bucket, seeded from the flight captures' frees. */
		struct CostModel
		{
			static constexpr std::size_t kBuckets = 6;  // < 1, 1-4, 4-16, 16-64, 64-256, >= 256 MiB
			std::array<double, kBuckets> ms{ 0.2, 0.2, 1.0, 3.0, 6.0, 15.0 };
			std::array<bool, kBuckets> slow{};

			static std::size_t Bucket(std::uint64_t a_bytes)
			{
				const std::uint64_t mib = a_bytes >> 20;
				return mib < 1 ? 0 : mib < 4 ? 1 : mib < 16 ? 2 : mib < 64 ? 3 : mib < 256 ? 4 : 5;
			}

			void Learn(std::size_t a_bucket, double a_ms) { ms[a_bucket] += 0.2 * (a_ms - ms[a_bucket]); }
		};

		struct ChooseContext
		{
			const CostModel* cost = nullptr;
			double remainingMs = 0.0;
			bool allowSlow = false;
			bool oldestAnyway = false;
			std::uint64_t workerBytes = 0;  // entries this large are the worker's, 0 when there is no worker
		};

		bool Workers(const rhi::DeferredFreeEntryView& a_entry, std::uint64_t a_workerBytes)
		{
			return a_workerBytes && a_entry.bytes >= a_workerBytes;
		}

		// The oldest entry that fits; else, at Force with nothing freed yet this window, the oldest. Never the worker's.
		std::int32_t Choose(void* a_ctx, const rhi::DeferredFreeEntryView* a_entries, std::uint32_t a_count) noexcept
		{
			const auto& context = *static_cast<const ChooseContext*>(a_ctx);
			std::int32_t oldest = -1;
			for (std::uint32_t i = 0; i < a_count; ++i) {
				if (Workers(a_entries[i], context.workerBytes))
					continue;
				if (oldest < 0)
					oldest = static_cast<std::int32_t>(i);
				const std::size_t bucket = CostModel::Bucket(a_entries[i].bytes);
				if (!context.allowSlow && context.cost->slow[bucket])
					continue;
				if (context.cost->ms[bucket] <= context.remainingMs)
					return static_cast<std::int32_t>(i);
			}
			return context.oldestAnyway ? oldest : -1;
		}

		// The oldest of the worker's entries.
		std::int32_t ChooseLarge(void* a_ctx, const rhi::DeferredFreeEntryView* a_entries, std::uint32_t a_count) noexcept
		{
			const std::uint64_t workerBytes = *static_cast<const std::uint64_t*>(a_ctx);
			for (std::uint32_t i = 0; i < a_count; ++i)
				if (Workers(a_entries[i], workerBytes))
					return static_cast<std::int32_t>(i);
			return -1;
		}

		/**
		 * @brief The thread that frees the large entries (WorkerBytes). AfterPresent wakes it when the queue holds one; it frees
		 * every large entry there is, oldest first, and sleeps again.
		 */
		struct Worker
		{
			std::mutex mutex;
			std::condition_variable wake;
			bool woken = false;
			std::once_flag started;
			std::atomic<std::uint64_t> items{ 0 }, bytes{ 0 }, maxUs{ 0 };

			void Wake()
			{
				std::call_once(started, [this] { std::thread([this] { Loop(); }).detach(); });
				{
					const std::lock_guard lock(mutex);
					woken = true;
				}
				wake.notify_one();
			}

			void Loop()
			{
				SetThreadDescription(GetCurrentThread(), L"CS free worker");
				const std::uint64_t workerBytes = WorkerBytes();
				for (;;) {
					{
						std::unique_lock lock(mutex);
						wake.wait(lock, [this] { return woken; });
						woken = false;
					}
					const auto device = Native::Device();
					if (!device)
						continue;
					for (;;) {
						rhi::DeferredFreeResult result{};
						{
							ZoneScopedN("CS.FreeSlice.Worker");
							result = device->Get().FreeOneDeferred(&ChooseLarge, const_cast<std::uint64_t*>(&workerBytes));
							ZoneValue(result.bytes);
						}
						if (!result.bytes)
							break;
						items.fetch_add(1, std::memory_order_relaxed);
						bytes.fetch_add(result.bytes, std::memory_order_relaxed);
						std::uint64_t seen = maxUs.load(std::memory_order_relaxed);
						const auto us = static_cast<std::uint64_t>(result.ms * 1000.0);
						while (us > seen && !maxUs.compare_exchange_weak(seen, us, std::memory_order_relaxed)) {
						}
					}
				}
			}
		};
		Worker g_worker;

		/** @brief The consuming thread's state. One thread at a time (g_consuming). */
		struct State
		{
			WaitHistory pace;
			WaitHistory presentWait;
			WaitHistory reflex;
			CostModel cost;
			std::shared_ptr<rhi::DevicePtr> device;
			bool active = false;
			bool empty = false;
			Window window = Window::Pace;
			Level level = Level::Slack;
			double exactMs = 0.0;
			double predictedMs = 0.0;
			double budgetMs = 0.0;
			Clock::time_point begin{};
			Clock::time_point runStart{};
			Clock::time_point runEnd{};
			Clock::time_point readyAt{};
			bool ran = false;
			bool readySeen = false;
			bool stopWhenReady = false;
			std::uint32_t items = 0;
			std::uint64_t bytes = 0;
		};
		State g_state;
		std::atomic_flag g_consuming = ATOMIC_FLAG_INIT;

		// 0 not decided yet, 1 on, 2 off.
		std::atomic<int> g_on{ 0 };
		std::atomic<bool> g_drainRequested{ false };
		std::atomic<std::uint64_t> g_budget{ 0 };
		std::atomic<std::uint64_t> g_presents{ 0 };
		// A Pace window ran since the last routed present.
		std::atomic<bool> g_paceRan{ false };
		// ResetHistory asked: the consuming thread clears the histories at its next window.
		std::atomic<bool> g_resetHistory{ false };

		/** @brief A window's history, for the windows that predict from one. Null for the exact and fixed ones. */
		WaitHistory* HistoryOf(State& a_state, Window a_window)
		{
			switch (a_window) {
			case Window::Pace:
				return &a_state.pace;
			case Window::PresentWait:
				return &a_state.presentWait;
			case Window::Reflex:
				return &a_state.reflex;
			default:
				return nullptr;
			}
		}

		/** @brief Slack's budget for a predicted wait: a little under it, or 0 when it is too short to use. */
		double SlackTarget(double a_predictedMs)
		{
			return a_predictedMs < kNoSlackMs ? 0.0 : a_predictedMs - (std::max)(kMinMarginMs, kMarginShare * a_predictedMs);
		}

		/** @brief Counts for the stats line, since the last one. */
		struct Counts
		{
			std::atomic<std::uint64_t> items[static_cast<std::size_t>(Level::Count)]{};
			std::atomic<std::uint64_t> bytes[static_cast<std::size_t>(Level::Count)]{};
			std::atomic<std::uint64_t> unroutedItems{ 0 };
			std::atomic<std::uint64_t> overruns{ 0 };
			std::atomic<std::uint64_t> maxOverrunUs{ 0 };
			std::atomic<std::uint64_t> peakCount{ 0 };
			std::atomic<std::uint64_t> peakBytes{ 0 };
			std::atomic<std::uint64_t> peakOldest{ 0 };
			std::atomic<std::uint64_t> watchdog{ 0 };
		};
		Counts g_counts;

		void AddMax(std::atomic<std::uint64_t>& a_max, std::uint64_t a_value)
		{
			for (std::uint64_t seen = a_max.load(std::memory_order_relaxed); a_value > seen && !a_max.compare_exchange_weak(seen, a_value, std::memory_order_relaxed);) {
			}
		}

		double Ms(Clock::duration a_duration)
		{
			return std::chrono::duration<double, std::milli>(a_duration).count();
		}

		std::uint64_t Age(const rhi::DeferredFreeStats& a_stats)
		{
			const std::uint64_t presents = g_presents.load(std::memory_order_relaxed);
			return a_stats.count && a_stats.oldestEpoch && presents > a_stats.oldestEpoch ? presents - a_stats.oldestEpoch : 0;
		}

		bool DrainSize(const rhi::DeferredFreeStats& a_stats)
		{
			const std::uint64_t budget = g_budget.load(std::memory_order_relaxed);
			const std::uint64_t limit = (std::max)(kDrainBytes, static_cast<std::uint64_t>(kDrainBudgetShare * static_cast<double>(budget)));
			return a_stats.count >= kDrainCount || a_stats.bytes[0] + a_stats.bytes[1] >= limit;
		}

		void LogStats(const rhi::DeferredFreeStats& a_stats)
		{
			std::uint64_t items[static_cast<std::size_t>(Level::Count)]{};
			std::uint64_t total = 0;
			std::uint64_t bytes = 0;
			for (std::size_t i = 0; i < std::size(items); ++i) {
				items[i] = g_counts.items[i].exchange(0, std::memory_order_relaxed);
				total += items[i];
				bytes += g_counts.bytes[i].exchange(0, std::memory_order_relaxed);
			}
			logger::info(
				"[ORG native] deferred frees: {} freed ({:.1f} MB) in slices (slack {}, floor {}, forced {}, drained {}, unrouted {}), overruns {} "
				"(max {:.2f} ms), backlog peak {} items / {:.1f} MB, oldest {} presents, slow sizes {}; queue now {} ({:.1f} MB); totals queued {}, "
				"freed {}, inline {}; worker {} freed ({:.1f} MB, longest {:.2f} ms)",
				total, static_cast<double>(bytes) / kMiB, items[0], items[1], items[2], items[3], g_counts.unroutedItems.exchange(0, std::memory_order_relaxed),
				g_counts.overruns.exchange(0, std::memory_order_relaxed), static_cast<double>(g_counts.maxOverrunUs.exchange(0, std::memory_order_relaxed)) / 1000.0,
				g_counts.peakCount.exchange(0, std::memory_order_relaxed), static_cast<double>(g_counts.peakBytes.exchange(0, std::memory_order_relaxed)) / kMiB,
				g_counts.peakOldest.exchange(0, std::memory_order_relaxed), g_counts.watchdog.load(std::memory_order_relaxed), a_stats.count,
				static_cast<double>(a_stats.bytes[0] + a_stats.bytes[1]) / kMiB, a_stats.queued, a_stats.freed, a_stats.inlineFreed,
				g_worker.items.exchange(0, std::memory_order_relaxed), static_cast<double>(g_worker.bytes.exchange(0, std::memory_order_relaxed)) / kMiB,
				static_cast<double>(g_worker.maxUs.exchange(0, std::memory_order_relaxed)) / 1000.0);
		}
	}

	bool On()
	{
		const int on = g_on.load(std::memory_order_acquire);
		if (on)
			return on == 1;
		static const bool s_switch = !Switches::Off("CS_FREE_SLICE");
		if (!s_switch) {
			g_on.store(2, std::memory_order_release);
			return false;
		}
		if (!Native::Active())
			return false;
		const auto device = Native::Device();
		if (!device)
			return false;
		int expected = 0;
		if (g_on.compare_exchange_strong(expected, 1, std::memory_order_acq_rel)) {
			device->Get().SetDeferredFrees(true);
			logger::info("[ORG native] driver memory frees run in the render thread's waits (CS_FREE_SLICE=0: where the memory is released)");
		}
		return g_on.load(std::memory_order_acquire) == 1;
	}

	void Begin(Window a_window, double a_exactMs)
	{
		if (!On() || g_consuming.test_and_set(std::memory_order_acquire))
			return;
		auto& s = g_state;
		s.device = Native::Device();
		if (!s.device) {
			g_consuming.clear(std::memory_order_release);
			return;
		}
		s.active = true;
		s.window = a_window;
		s.exactMs = a_exactMs;
		s.begin = Clock::now();
		s.ran = false;
		s.readySeen = false;
		s.stopWhenReady = false;
		s.items = 0;
		s.bytes = 0;
		if (g_resetHistory.exchange(false, std::memory_order_acq_rel)) {
			s.pace.Reset();
			s.presentWait.Reset();
			s.reflex.Reset();
		}

		double target = 0.0;
		switch (a_window) {
		case Window::Pace:
		case Window::PresentWait:
		case Window::Reflex:
			s.predictedMs = HistoryOf(s, a_window)->Low();
			target = SlackTarget(s.predictedMs);
			break;
		case Window::Limiter:
		case Window::Inactive:
			s.predictedMs = (std::max)(a_exactMs, 0.0);
			target = (std::max)(s.predictedMs - kLimiterMarginMs, 0.0);
			break;
		case Window::Unrouted:
			s.predictedMs = kUnroutedMs;
			target = kUnroutedMs;
			break;
		default:
			s.predictedMs = 0.0;
			break;
		}
		if (a_window == Window::Pace)
			g_paceRan.store(true, std::memory_order_relaxed);

		auto& device = s.device->Get();
		const rhi::DeferredFreeStats stats = device.DeferredFrees();
		s.empty = stats.count == 0;
		const std::uint64_t age = Age(stats);
		const bool drainRequested = g_drainRequested.exchange(false, std::memory_order_acq_rel);
		if (s.empty) {
			s.level = target > 0.0 ? Level::Slack : Level::Floor;
			s.budgetMs = 0.0;
		} else if (drainRequested || Vram::Target::Over() || DrainSize(stats) || Util::MenuState::Open(Util::MenuState::Menu::Loading)) {
			s.level = Level::Drain;
			s.budgetMs = 0.0;
			ZoneScopedN("CS.FreeSlice");
			ZoneValue(stats.bytes[0] + stats.bytes[1]);
			[[maybe_unused]] char text[32];
			[[maybe_unused]] const int length = std::snprintf(text, sizeof(text), "%s drain", kWindowNames[static_cast<std::size_t>(a_window)]);
			ZoneText(text, length > 0 ? static_cast<std::size_t>(length) : 0);
			const std::uint32_t freed = device.FreeAllDeferred();
			s.items = freed;
			s.bytes = stats.bytes[0] + stats.bytes[1];
			s.empty = true;
		} else if (stats.bytes[0] + stats.bytes[1] >= kForceBytes || stats.count >= kForceCount || age >= ForcePresents()) {
			s.level = Level::Force;
			s.budgetMs = (std::max)(target, FloorMs());
		} else if (target > 0.0) {
			s.level = Level::Slack;
			s.budgetMs = target;
		} else {
			s.level = Level::Floor;
			s.budgetMs = FloorMs();
		}
	}

	void Run(bool (*a_ready)(void*), void* a_ctx, bool a_stopWhenReady)
	{
		auto& s = g_state;
		if (!s.active)
			return;
		s.stopWhenReady = a_stopWhenReady;
		// With nothing to free, the condition is still read once, so a wait already over records as none.
		if (s.empty) {
			if (a_ready && a_ready(a_ctx)) {
				s.readySeen = true;
				s.readyAt = Clock::now();
			}
			return;
		}
		ZoneScopedN("CS.FreeSlice");
		ZoneValue(static_cast<std::uint64_t>(s.budgetMs * 1000.0));
		[[maybe_unused]] char text[32];
		[[maybe_unused]] const int length = std::snprintf(text, sizeof(text), "%s %s", kWindowNames[static_cast<std::size_t>(s.window)], kLevelNames[static_cast<std::size_t>(s.level)]);
		ZoneText(text, length > 0 ? static_cast<std::size_t>(length) : 0);
		s.ran = true;
		s.runStart = Clock::now();
		auto& device = s.device->Get();
		for (;;) {
			const auto now = Clock::now();
			if (a_ready && !s.readySeen && a_ready(a_ctx)) {
				s.readySeen = true;
				s.readyAt = now;
			}
			// The wait is over: slack is used up. Floor and Force still spend theirs, so the queue moves without slack, except in a
			// window whose end is another thread's start (PresentWait).
			if (s.readySeen && (s.level == Level::Slack || s.stopWhenReady))
				break;
			const double remaining = s.budgetMs - Ms(now - s.runStart);
			const bool oldestAnyway = s.level == Level::Force && s.items == 0 && !(s.stopWhenReady && s.readySeen);
			if (remaining <= 0.0 && !oldestAnyway)
				break;
			ChooseContext context{ &s.cost, (std::max)(remaining, 0.0), s.window == Window::Unrouted, oldestAnyway, WorkerBytes() };
			rhi::DeferredFreeResult result{};
			{
				ZoneScopedN("CS.FreeSlice.Item");
				result = device.FreeOneDeferred(&Choose, &context);
				ZoneValue(result.bytes);
				if (result.site)
					ZoneText(result.site, std::strlen(result.site));
			}
			if (!result.bytes)
				break;
			++s.items;
			s.bytes += result.bytes;
			const std::size_t bucket = CostModel::Bucket(result.bytes);
			s.cost.Learn(bucket, result.ms);
			if (result.ms > kWatchdogMs && !s.cost.slow[bucket]) {
				s.cost.slow[bucket] = true;
				g_counts.watchdog.fetch_add(1, std::memory_order_relaxed);
				logger::warn("[ORG native] a deferred {} free of {:.1f} MB took {:.1f} ms: frees of this size now wait for a forced item, a drain or a menu",
					result.site ? result.site : "", static_cast<double>(result.bytes) / kMiB, result.ms);
			}
		}
		s.runEnd = Clock::now();
	}

	double End(std::int64_t a_readyAtNs)
	{
		auto& s = g_state;
		if (!s.active)
			return 0.0;
		const auto now = Clock::now();
		const double sliceMs = s.ran ? Ms(s.runEnd - s.runStart) : 0.0;
		if (!s.readySeen && a_readyAtNs > 0) {
			s.readySeen = true;
			s.readyAt = (std::max)(Clock::time_point(std::chrono::duration_cast<Clock::duration>(std::chrono::nanoseconds(a_readyAtNs))), s.begin);
		}
		double overrunMs = 0.0;
		if (auto* history = HistoryOf(s, s.window)) {
			// The wait the frame would have had without the slice: until its condition turned true, or the slice and the wait after it
			// (End comes after that wait). Reflex's sleep has no condition to read: its wake time is absolute, so the slice and the
			// sleep after it together are the wait.
			const double wouldBe = s.readySeen ? Ms(s.readyAt - s.begin) : Ms(now - s.begin);
			history->Add(wouldBe);
			if (s.readySeen && s.ran)
				overrunMs = (std::max)(Ms(s.runEnd - s.readyAt), 0.0);
		} else if (s.window == Window::Limiter || s.window == Window::Inactive) {
			overrunMs = (std::max)(sliceMs - s.exactMs, 0.0);
		}
		const auto level = static_cast<std::size_t>(s.level);
		if (s.items) {
			g_counts.items[level].fetch_add(s.items, std::memory_order_relaxed);
			g_counts.bytes[level].fetch_add(s.bytes, std::memory_order_relaxed);
			if (s.window == Window::Unrouted)
				g_counts.unroutedItems.fetch_add(s.items, std::memory_order_relaxed);
		}
		if (overrunMs > kOverrunNoiseMs) {
			g_counts.overruns.fetch_add(1, std::memory_order_relaxed);
			AddMax(g_counts.maxOverrunUs, static_cast<std::uint64_t>(overrunMs * 1000.0));
		}
		if (s.window == Window::Pace) {
			TracyPlot("CS.FreeSlice.PredictedMs", s.predictedMs);
			TracyPlot("CS.FreeSlice.BudgetMs", s.empty ? 0.0 : s.budgetMs);
			TracyPlot("CS.FreeSlice.UsedMs", sliceMs);
			TracyPlot("CS.FreeSlice.OverrunMs", overrunMs);
			TracyPlot("CS.FreeSlice.Level", static_cast<std::int64_t>(s.level));
		}
		s.active = false;
		s.device.reset();
		g_consuming.clear(std::memory_order_release);
		return sliceMs;
	}

	void AfterPresent(bool a_unrouted)
	{
		if (!On())
			return;
		const auto device = Native::Device();
		if (!device)
			return;
		const std::uint64_t presents = g_presents.fetch_add(1, std::memory_order_relaxed) + 1;
		device->Get().SetDeferredEpoch(presents);
		const rhi::DeferredFreeStats stats = device->Get().DeferredFrees();
		Vram::Target::SetPendingFrees(stats.bytes[0]);
		const std::uint64_t backlog = stats.bytes[0] + stats.bytes[1];
		const std::uint64_t age = Age(stats);
		AddMax(g_counts.peakCount, stats.count);
		AddMax(g_counts.peakBytes, backlog);
		AddMax(g_counts.peakOldest, age);
		TracyPlot("CS.FreeSlice.BacklogMiB", static_cast<double>(backlog) / kMiB);
		TracyPlot("CS.FreeSlice.BacklogCount", static_cast<std::int64_t>(stats.count));
		TracyPlot("CS.FreeSlice.OldestPresents", static_cast<std::int64_t>(age));
		if (WorkerBytes() && stats.count)
			g_worker.Wake();
		// A routed present that was not queued has no frame latency wait to free in: the queue still moves here.
		const bool paceRan = g_paceRan.exchange(false, std::memory_order_relaxed);
		if (a_unrouted || (!paceRan && stats.count)) {
			Begin(a_unrouted ? Window::Unrouted : Window::Present);
			Run();
			End();
		}
		if (presents % kStatsPresents == 0)
			LogStats(device->Get().DeferredFrees());
	}

	void NoWait(Window a_window)
	{
		if (!On() || g_consuming.test_and_set(std::memory_order_acquire))
			return;
		if (g_resetHistory.exchange(false, std::memory_order_acq_rel)) {
			g_state.pace.Reset();
			g_state.presentWait.Reset();
			g_state.reflex.Reset();
		}
		if (auto* history = HistoryOf(g_state, a_window))
			history->Add(0.0);
		g_consuming.clear(std::memory_order_release);
	}

	void ResetHistory()
	{
		g_resetHistory.store(true, std::memory_order_release);
	}

	void RequestDrain()
	{
		g_drainRequested.store(true, std::memory_order_release);
	}

	void NoteBudget(std::uint64_t a_bytes)
	{
		g_budget.store(a_bytes, std::memory_order_relaxed);
	}
}
