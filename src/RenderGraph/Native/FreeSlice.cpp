#include "RenderGraph/Native/FreeSlice.h"

#include "RenderGraph/Native/Native.h"
#include "Utils/AtomicStats.h"
#include "Utils/MenuState.h"
#include "Vram/Target.h"

#include <rhi.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <optional>

namespace RenderGraph::Engine::Native::FreeSlice
{
	namespace
	{
		using Clock = std::chrono::steady_clock;
		constexpr double kMiB = 1024.0 * 1024.0;

		constexpr double kNoSlackMs = 0.5;  // a shorter predicted wait counts as no slack
		// Slack's budget stays this far under the predicted wait, whichever is more.
		constexpr double kMinMarginMs = 0.25;
		constexpr double kMarginShare = 0.2;
		constexpr double kLimiterMarginMs = 0.25;  // a limiter's sleep is exact, so only its timer needs room
		constexpr double kUnroutedMs = 2.0;        // a menu's or loading screen's present, where a hitch is not seen
		// Force: at least this much, this many entries, or an oldest entry this many presents old.
		constexpr std::uint64_t kForceBytes = 128ull << 20;
		constexpr std::uint32_t kForceCount = 64;
		// Drain: this many entries, as Vulkan's allocation limit (4096 on NVIDIA) counts them too, or the larger of the two sizes.
		constexpr std::uint32_t kDrainCount = 256;
		constexpr std::uint64_t kDrainBytes = 512ull << 20;
		constexpr double kDrainBudgetShare = 0.04;
		constexpr double kWatchdogMs = 20.0;      // one slower free leaves its size to Force, Drain and unrouted presents
		constexpr double kOverrunNoiseMs = 0.05;  // noise in the overrun count
		constexpr std::uint64_t kStatsPresents = 600;

		constexpr double kFloorMs = 0.25;  // only frees estimated to fit it run when there is no wait
		constexpr std::uint64_t kForcePresents = 60;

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

		/** @brief The last 64 would-be waits of a window. */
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

			/** @brief Their 20th percentile, or 0 for no prediction until 8 are known. */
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

		/** @brief Measured ms per free, an average per size bucket. */
		struct CostModel
		{
			static constexpr std::size_t kBuckets = 6;  // < 1, 1-4, 4-16, 16-64, 64-256, >= 256 MiB
			std::array<double, kBuckets> ms{ 0.2, 0.2, 1.0, 3.0, 6.0, 15.0 };
			std::array<bool, kBuckets> slow{};

			static std::size_t Bucket(std::uint64_t a_bytes)
			{
				const auto bits = static_cast<std::size_t>(std::bit_width(a_bytes >> 20));  // of the MiB; a bucket covers two
				return (std::min)((bits + 1) / 2, kBuckets - 1);
			}

			void Learn(std::size_t a_bucket, double a_ms) { ms[a_bucket] += 0.2 * (a_ms - ms[a_bucket]); }
		};

		struct ChooseContext
		{
			const CostModel* cost = nullptr;
			double remainingMs = 0.0;
			bool allowSlow = false;
			bool oldestFirst = false;
			bool oldestAnyway = false;
		};

		/** @brief The oldest entry that fits, else with oldestAnyway the oldest. oldestFirst takes the oldest (entry 0) without looking at its size. */
		std::int32_t Choose(void* a_ctx, const rhi::DeferredFreeEntryView* a_entries, std::uint32_t a_count) noexcept
		{
			const auto& context = *static_cast<const ChooseContext*>(a_ctx);
			if (context.oldestFirst && a_count)
				return 0;
			for (std::uint32_t i = 0; i < a_count; ++i) {
				const std::size_t bucket = CostModel::Bucket(a_entries[i].bytes);
				if (!context.allowSlow && context.cost->slow[bucket])
					continue;
				if (context.cost->ms[bucket] <= context.remainingMs)
					return static_cast<std::int32_t>(i);
			}
			return context.oldestAnyway && a_count ? 0 : -1;
		}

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
			bool overdue = false;  // the oldest entry is kForcePresents old
			Window window = Window::Pace;
			Level level = Level::Slack;
			double exactMs = 0.0;
			double predictedMs = 0.0;
			double budgetMs = 0.0;
			Clock::time_point begin{};
			Clock::time_point runStart{};
			Clock::time_point runEnd{};
			std::optional<Clock::time_point> readyAt;
			bool ran = false;
			std::uint32_t items = 0;
			std::uint64_t bytes = 0;
		};
		State g_state;
		std::atomic_flag g_consuming = ATOMIC_FLAG_INIT;

		std::atomic<bool> g_on{ false };  // set once the native device is there
		std::atomic<bool> g_drainRequested{ false };
		std::atomic<std::uint64_t> g_presents{ 0 };
		std::atomic<bool> g_paceRan{ false };       // since the last routed present
		std::atomic<bool> g_resetHistory{ false };  // the consuming thread clears the histories at its next window

		/** @brief The history a window predicts from, or null. */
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

		void ResetIfAsked(State& a_state)
		{
			if (g_resetHistory.exchange(false, std::memory_order_acq_rel))
				a_state.pace = a_state.presentWait = a_state.reflex = {};
		}

		double SlackTarget(double a_predictedMs)
		{
			return a_predictedMs < kNoSlackMs ? 0.0 : a_predictedMs - (std::max)(kMinMarginMs, kMarginShare * a_predictedMs);
		}

		/** @brief For the stats line, since the last one. */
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
			const std::uint64_t limit = (std::max)(kDrainBytes, static_cast<std::uint64_t>(kDrainBudgetShare * static_cast<double>(Vram::Target().DriverBudget())));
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
				"freed {}, inline {}",
				total, static_cast<double>(bytes) / kMiB, items[0], items[1], items[2], items[3], g_counts.unroutedItems.exchange(0, std::memory_order_relaxed),
				g_counts.overruns.exchange(0, std::memory_order_relaxed), static_cast<double>(g_counts.maxOverrunUs.exchange(0, std::memory_order_relaxed)) / 1000.0,
				g_counts.peakCount.exchange(0, std::memory_order_relaxed), static_cast<double>(g_counts.peakBytes.exchange(0, std::memory_order_relaxed)) / kMiB,
				g_counts.peakOldest.exchange(0, std::memory_order_relaxed), g_counts.watchdog.load(std::memory_order_relaxed), a_stats.count,
				static_cast<double>(a_stats.bytes[0] + a_stats.bytes[1]) / kMiB, a_stats.queued, a_stats.freed, a_stats.inlineFreed);
		}
	}

	bool On()
	{
		if (g_on.load(std::memory_order_acquire))
			return true;
		const auto device = Native::Device();
		if (!device)
			return false;
		if (!g_on.exchange(true, std::memory_order_acq_rel)) {
			device->Get().SetDeferredFrees(true);
			logger::info("[ORG native] driver memory frees run in the render thread's waits");
		}
		return true;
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
		s.readyAt.reset();
		s.items = 0;
		s.bytes = 0;
		ResetIfAsked(s);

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
			s.predictedMs = target = kUnroutedMs;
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
		const std::uint64_t bytes = stats.bytes[0] + stats.bytes[1];
		const bool drainRequested = g_drainRequested.exchange(false, std::memory_order_acq_rel);
		s.level = target > 0.0 ? Level::Slack : Level::Floor;
		s.budgetMs = 0.0;
		s.overdue = Age(stats) >= kForcePresents;
		if (s.empty)
			return;
		if (drainRequested || Vram::Target().Over() || DrainSize(stats) || Util::MenuState::Open(Util::MenuState::Menu::Loading)) {
			s.level = Level::Drain;
			ZoneScopedN("CS.FreeSlice");
			ZoneValue(bytes);
			[[maybe_unused]] char text[32];
			[[maybe_unused]] const int length = std::snprintf(text, sizeof(text), "%s drain", kWindowNames[static_cast<std::size_t>(a_window)]);
			ZoneText(text, length > 0 ? static_cast<std::size_t>(length) : 0);
			s.ran = true;
			s.runStart = Clock::now();
			s.items = device.FreeAllDeferred();
			s.runEnd = Clock::now();
			s.bytes = bytes;
			s.empty = true;
		} else if (bytes >= kForceBytes || stats.count >= kForceCount || s.overdue) {
			s.level = Level::Force;
			s.budgetMs = (std::max)(target, kFloorMs);
		} else {
			s.budgetMs = target > 0.0 ? target : kFloorMs;
		}
	}

	void Run(const std::function<bool()>& a_ready, bool a_stopWhenReady)
	{
		auto& s = g_state;
		if (!s.active)
			return;
		if (s.empty) {  // the condition is still read, so a wait already over records as none
			if (a_ready && a_ready())
				s.readyAt = Clock::now();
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
			if (a_ready && !s.readyAt && a_ready())
				s.readyAt = now;
			// The wait is over. Floor and Force still spend their budget, so the queue moves without slack, but not where another thread waits.
			if (s.readyAt && (s.level == Level::Slack || a_stopWhenReady))
				break;
			const double remaining = s.budgetMs - Ms(now - s.runStart);
			// An overdue entry goes before the ones that fit. New small frees would otherwise use up every window, and a large one never goes.
			const bool oldestAnyway = s.level == Level::Force && s.items == 0;
			if (remaining <= 0.0 && !oldestAnyway)
				break;
			ChooseContext context{ &s.cost, (std::max)(remaining, 0.0), s.window == Window::Unrouted, oldestAnyway && s.overdue, oldestAnyway };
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
		if (!s.readyAt && a_readyAtNs > 0)
			s.readyAt = (std::max)(Clock::time_point(std::chrono::duration_cast<Clock::duration>(std::chrono::nanoseconds(a_readyAtNs))), s.begin);
		double overrunMs = 0.0;
		if (auto* history = HistoryOf(s, s.window)) {
			// The wait without the slice. Reflex has no condition to read, but its wake time is absolute, so the slice and its sleep are the wait.
			// A drain runs before the condition is first read, so its own time would count as waiting.
			if (s.level != Level::Drain)
				history->Add(Ms(s.readyAt.value_or(now) - s.begin));
			if (s.readyAt && s.ran)
				overrunMs = (std::max)(Ms(s.runEnd - *s.readyAt), 0.0);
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
			Util::AtomicMax(g_counts.maxOverrunUs, static_cast<std::uint64_t>(overrunMs * 1000.0));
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
		Vram::Target().SetPendingFrees(stats.bytes[0]);
		const std::uint64_t backlog = stats.bytes[0] + stats.bytes[1];
		const std::uint64_t age = Age(stats);
		Util::AtomicMax(g_counts.peakCount, stats.count);
		Util::AtomicMax(g_counts.peakBytes, backlog);
		Util::AtomicMax(g_counts.peakOldest, age);
		TracyPlot("CS.FreeSlice.BacklogMiB", static_cast<double>(backlog) / kMiB);
		TracyPlot("CS.FreeSlice.BacklogCount", static_cast<std::int64_t>(stats.count));
		TracyPlot("CS.FreeSlice.OldestPresents", static_cast<std::int64_t>(age));
		// A routed present that was not queued has no frame latency wait to free in.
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
		ResetIfAsked(g_state);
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
}
