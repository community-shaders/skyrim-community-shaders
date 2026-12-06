// The build pump and the pipeline lane.

#include "Features/DrawcallLimitFix/Core/Gpu/BuildExecutor.h"

#include "Features/DrawcallLimitFix/Core/Runtime/SceneScheduler.h"
#include "Features/DrawcallLimitFix/Diagnostics/Observation.h"
#include "RenderGraph/Async/Lanes.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <utility>
#include <vector>

#include <ORGModuleServices/Async/InboxQueue.h>
#include <ORGModuleServices/Async/SerializedTaskPump.h>

namespace DCLF
{
	namespace
	{
		using Clock = std::chrono::steady_clock;

		/**
		 * @brief A lock-free, width-limited pump onto two runner pools. Foreground runners are Preparation jobs, at most BuildWidth()
		 * at once, and take shader stages and pipeline builds. Background runners are Background jobs, at most the executor's
		 * BackgroundLimit() at once less the frame-critical jobs' workers, and take every kind, background builds last. The executor
		 * widens Background to every worker while no world frame renders (the main menu and loading screens), while a load hold keeps
		 * the world off screen and while play's builds are queued, and narrows it otherwise. So the startup pipeline step builds on
		 * every worker at the menu, play's builds take every spare worker until they are done, and the idle pump stays out of the
		 * frame's way. A runner gives its slot back
		 * only once its count reads zero, then looks once more, so a push that found every slot taken is never left without a runner.
		 *
		 * Shader stages run before queued pipeline builds. A stage is mostly a disk cache hit of a few milliseconds, and a pipeline
		 * build can take a hundred. A stage behind a load's builds held its pipeline, and the objects drawn with it, for seconds.
		 * Background builds run last: with a cold driver cache the startup pipeline step queues over a thousand builds of 50-300 ms,
		 * and play's builds behind them held a load's objects for minutes.
		 */
		struct BuildPump
		{
			using Task = std::function<void()>;
			struct Item
			{
				Task task;
				Clock::time_point queued;
			};
			struct Pool
			{
				org::async::TaskClass job;
				const char* name;
				std::atomic<unsigned> runners{ 0 };
			};

			std::array<org::async::InboxQueue<Item>, kBuildKinds> tasks;  // BuildKind order: stages first; runners never spin on each other
			// Tasks queued: all kinds, and the foreground runners' (stages and pipeline builds). A pop may precede its push's count, so
			// these can read below zero for a moment.
			std::atomic<std::int64_t> queued{ 0 }, foregroundQueued{ 0 };
			Pool foreground{ ::RenderGraph::Frame::Executor::Preparation, "DCLF builds" };
			Pool background{ ::RenderGraph::Frame::Executor::Background, "DCLF background builds" };
			// Tasks running now, the most at once since the last stats take, and the time all tasks ran (for builds at once on average).
			std::atomic<unsigned> running{ 0 }, peakRunning{ 0 };
			std::atomic<std::uint64_t> busyNanoseconds{ 0 };
			// Play's builds (every kind but Background): queued and finished so far, in flight, and the current batch's start.
			std::atomic<std::uint64_t> foregroundSubmitted{ 0 }, foregroundFinished{ 0 }, batchBase{ 0 };
			std::atomic<std::int64_t> foregroundInFlight{ 0 };
			std::atomic<Clock::rep> batchStart{ 0 };

			unsigned Width(const Pool& a_pool) const
			{
				if (&a_pool == &foreground)
					return BuildWidth();
				// A worker moves to a frame-critical job only when its running job ends, and a build runs for hundreds of
				// milliseconds. With every worker in a build, the frames under a load hold took up to a second each, so the
				// frame-critical jobs' share of workers stays free.
				auto& executor = ::RenderGraph::Frame::SharedExecutor();
				const unsigned spare = executor.Workers() > executor.FrameJobs() ? executor.Workers() - executor.FrameJobs() : 1u;
				return (std::max)(1u, (std::min)(executor.BackgroundLimit(), spare));
			}
			std::int64_t Queued(const Pool& a_pool) const { return (&a_pool == &foreground ? foregroundQueued : queued).load(); }

			// CS_DCLF_STATS: each kind's queue waits and run times in ms, and the deepest queue, under statsLock.
			std::mutex statsLock;
			std::array<std::vector<float>, kBuildKinds> waits, runs;
			std::int64_t deepest = 0;

			bool Submit(BuildKind a_kind, Task a_task)
			{
				tasks[static_cast<std::size_t>(a_kind)].Push({ std::move(a_task), Clock::now() });
				const std::int64_t depth = queued.fetch_add(1) + 1;
				const bool foregroundKind = a_kind != BuildKind::Background;
				if (foregroundKind) {
					foregroundQueued.fetch_add(1);
					const std::uint64_t before = foregroundSubmitted.fetch_add(1);
					// The first task with none in flight starts a batch: the progress counts from here.
					if (foregroundInFlight.fetch_add(1) == 0) {
						batchBase.store(before, std::memory_order_relaxed);
						batchStart.store(Clock::now().time_since_epoch().count(), std::memory_order_relaxed);
					}
				}
				if (Diagnostics::Observe().stats) {
					std::scoped_lock lock(statsLock);
					deepest = (std::max)(deepest, depth);
				}
				if (foregroundKind && TakeRunner(foreground))
					Dispatch(foreground);
				else if (TakeRunner(background))
					Dispatch(background);
				return true;
			}

			bool TakeRunner(Pool& a_pool)
			{
				for (unsigned count = a_pool.runners.load(); count < Width(a_pool);)
					if (a_pool.runners.compare_exchange_weak(count, count + 1))
						return true;
				return false;
			}

			// Holds a runner slot of a_pool.
			void Dispatch(Pool& a_pool)
			{
				::RenderGraph::Frame::SharedExecutor().Dispatch(SceneScheduler::Scope(), a_pool.job, org::async::TaskDispatch::Cpu, a_pool.name,
					[this, pool = &a_pool](const org::async::TaskContext&) { Run(*pool); });
			}

			void Run(Pool& a_pool)
			{
				Item item;
				const std::size_t kinds = &a_pool == &foreground ? static_cast<std::size_t>(BuildKind::Background) : tasks.size();
				std::size_t kind = 0;
				while (kind < kinds && !tasks[kind].TryPop(item))
					++kind;
				if (kind < kinds) {
					queued.fetch_sub(1);
					if (kind != static_cast<std::size_t>(BuildKind::Background))
						foregroundQueued.fetch_sub(1);
					const unsigned now = running.fetch_add(1) + 1;
					for (unsigned peak = peakRunning.load(); now > peak && !peakRunning.compare_exchange_weak(peak, now);) {
					}
					const auto start = Clock::now();
					// ORG's tasks report failures through their artifacts. Nothing may stop the pump.
					try {
						item.task();
					} catch (...) {
					}
					const auto end = Clock::now();
					running.fetch_sub(1);
					if (kind != static_cast<std::size_t>(BuildKind::Background)) {
						foregroundFinished.fetch_add(1);
						foregroundInFlight.fetch_sub(1);
					}
					busyNanoseconds.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(end - start).count()));
					if (Diagnostics::Observe().stats) {
						const auto ms = [](Clock::duration a_span) { return std::chrono::duration<float, std::milli>(a_span).count(); };
						std::scoped_lock lock(statsLock);
						waits[kind].push_back(ms(start - item.queued));
						runs[kind].push_back(ms(end - start));
					}
				}
				// A runner past the width, after the executor narrowed Background, gives its slot back. The others keep running.
				if (Queued(a_pool) > 0 && a_pool.runners.load() <= Width(a_pool)) {
					Dispatch(a_pool);  // keeps the slot, behind whatever the pool queued meanwhile
					return;
				}
				a_pool.runners.fetch_sub(1);
				// Catch a push that counted after the read above and found every slot taken.
				if (Queued(a_pool) > 0 && TakeRunner(a_pool))
					Dispatch(a_pool);
			}
		};

		BuildPump& Pump()
		{
			// Never destroyed, because builds may still complete while the process tears down.
			static auto* pump = new BuildPump;
			return *pump;
		}
	}

	struct BackgroundBuild::State
	{
		std::mutex lock;
		std::function<void()> task;
		bool submitted = false, promoted = false;
		std::atomic<bool> taken{ false };

		/** @brief The queued task: the first queue to reach it runs it, the other finds it taken. */
		static std::function<void()> Runner(const std::shared_ptr<State>& a_state)
		{
			return [a_state] {
				if (a_state->taken.exchange(true, std::memory_order_acq_rel))
					return;
				std::function<void()> task;
				{
					std::scoped_lock guard(a_state->lock);
					task = std::move(a_state->task);
				}
				if (task)
					task();
			};
		}
	};

	void BackgroundBuild::Promote()
	{
		if (!state)
			return;
		{
			std::scoped_lock guard(state->lock);
			if (std::exchange(state->promoted, true) || !state->submitted)
				return;  // promoted already, or the submitter queues it as a pipeline build
		}
		if (!state->taken.load(std::memory_order_acquire))
			Pump().Submit(BuildKind::Pipeline, State::Runner(state));
	}

	std::function<bool(std::function<void()>)> BackgroundSubmitter(std::shared_ptr<BackgroundBuild> a_handle)
	{
		a_handle->state = std::make_shared<BackgroundBuild::State>();
		return [state = a_handle->state](std::function<void()> a_task) {
			bool promoted = false;
			{
				std::scoped_lock guard(state->lock);
				state->task = std::move(a_task);
				state->submitted = true;
				promoted = state->promoted;
			}
			return Pump().Submit(promoted ? BuildKind::Pipeline : BuildKind::Background, BackgroundBuild::State::Runner(state));
		};
	}

	unsigned BuildWidth()
	{
		return (std::max)(1u, ::RenderGraph::Frame::SharedWorkers() / 2);
	}

	std::uint64_t BuildPumpBusyNanoseconds()
	{
		return Pump().busyNanoseconds.load(std::memory_order_relaxed);
	}

	ForegroundBuildProgress GetForegroundBuildProgress()
	{
		auto& pump = Pump();
		ForegroundBuildProgress progress;
		progress.active = pump.foregroundInFlight.load(std::memory_order_relaxed) > 0;
		if (!progress.active)
			return progress;
		const std::uint64_t base = pump.batchBase.load(std::memory_order_relaxed);
		const std::uint64_t submitted = pump.foregroundSubmitted.load(std::memory_order_relaxed);
		const std::uint64_t finished = pump.foregroundFinished.load(std::memory_order_relaxed);
		progress.total = submitted > base ? submitted - base : 0;
		progress.finished = (std::min)(finished > base ? finished - base : 0, progress.total);
		const auto start = Clock::time_point(Clock::duration(pump.batchStart.load(std::memory_order_relaxed)));
		progress.seconds = std::chrono::duration<double>(Clock::now() - start).count();
		return progress;
	}

	std::function<bool(std::function<void()>)> BuildSubmitter(BuildKind a_kind)
	{
		return [a_kind](std::function<void()> a_task) { return Pump().Submit(a_kind, std::move(a_task)); };
	}

	BuildPumpStats TakeBuildPumpStats()
	{
		auto& pump = Pump();
		BuildPumpStats out;
		std::scoped_lock lock(pump.statsLock);
		const auto summarize = [](std::vector<float>& a_ms, BuildPumpStats::Spread& a_out) {
			if (a_ms.empty())
				return;
			std::sort(a_ms.begin(), a_ms.end());
			a_out.p50 = a_ms[a_ms.size() / 2];
			a_out.p95 = a_ms[(std::min)(a_ms.size() - 1, a_ms.size() * 95 / 100)];
			a_out.max = a_ms.back();
			for (const float ms : a_ms)
				a_out.total += ms;
			a_ms.clear();
		};
		for (std::size_t k = 0; k < out.kinds.size(); ++k) {
			out.kinds[k].tasks = static_cast<std::uint32_t>(pump.runs[k].size());
			summarize(pump.waits[k], out.kinds[k].wait);
			summarize(pump.runs[k], out.kinds[k].run);
		}
		out.deepest = static_cast<std::uint32_t>((std::max<std::int64_t>)(std::exchange(pump.deepest, 0), 0));
		out.width = pump.Width(pump.foreground);
		out.backgroundWidth = pump.Width(pump.background);
		out.peakRunning = pump.peakRunning.exchange(0);
		return out;
	}

	namespace
	{
		std::atomic<void (*)()> laneDrain{ nullptr };

		org::async::SerializedTaskPump& Lane()
		{
			// Never destroyed, because completions may still arrive while the process tears down.
			static auto& lane = ::RenderGraph::Frame::MakeLane(
				{ "DCLF pipeline lane", ::RenderGraph::Frame::Executor::Coordinator, org::async::TaskDispatch::Cpu,
					[] { logger::error("[DCLF] the pipeline lane was refused by the executor; no Lighting pipeline is admitted from here on"); } },
				[] {
					if (auto* drain = laneDrain.load(std::memory_order_acquire))
						drain();
				});
			return lane;
		}
	}

	void SetPipelineLaneDrain(void (*a_drain)())
	{
		laneDrain.store(a_drain, std::memory_order_release);
		WakePipelineLane();
	}

	void WakePipelineLane()
	{
		(void)Lane().Notify();
	}
}
