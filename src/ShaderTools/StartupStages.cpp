#include "ShaderTools/StartupStages.h"

#include "Features/DrawcallLimitFix.h"
#include "Globals.h"
#include "RenderGraph/Async/Lanes.h"
#include "Utils/Format.h"
#include "Utils/SharedShaderStore.h"

#ifdef DEVBENCH_BRIDGE_ENABLED
#	include <DevBenchAPI.h>
#endif

#include <ORGModuleServices/Async/InboxQueue.h>

#include <atomic>
#include <chrono>

namespace StartupStages
{
	namespace
	{
		using Clock = std::chrono::steady_clock;

		std::atomic<bool> open{ false }, asking{ false }, stopped{ false };
		std::atomic<std::uint64_t> total{ 0 }, unfinished{ 0 };
		std::atomic<std::uint32_t> stagesInFlight{ 0 };
		// A batch lasts from the first request until FinishBatch finds nothing left.
		std::atomic<bool> batchRuns{ false };
		std::atomic<Clock::rep> batchStart{ 0 }, batchEnd{ 0 };

		Clock::rep Now() { return Clock::now().time_since_epoch().count(); }
		double Milliseconds(Clock::rep a_from, Clock::rep a_to) { return std::chrono::duration<double, std::milli>(Clock::duration(a_to - a_from)).count(); }

		// Never destroyed: a compile may end while the process tears down.
		org::async::InboxQueue<std::function<void()>>& Asks()
		{
			static auto* asks = new org::async::InboxQueue<std::function<void()>>;
			return *asks;
		}

		/** @brief Play's own compiles queue behind these stages in the build pump, so it never holds many. */
		std::uint32_t MostInFlight() { return 2 * RenderGraph::Frame::SharedExecutor().Workers(); }

		void Drain();
		void Wake()
		{
			static auto& lane = RenderGraph::Frame::MakeLane(
				{ "CS startup stages", RenderGraph::Frame::Executor::Background, org::async::TaskDispatch::Cpu, [] { logger::warn("The startup stages stopped"); } }, &Drain);
			(void)lane.Notify();
		}

		void Add()
		{
			total.fetch_add(1, std::memory_order_relaxed);
			unfinished.fetch_add(1);
			if (!batchRuns.load() && !batchRuns.exchange(true)) {
				batchStart.store(Now(), std::memory_order_relaxed);
				// With the end's line, a log tells whether compilation still goes on.
				logger::info("Compilation started");
			}
		}

		void FinishBatch()
		{
			do {
				// Requests that came meanwhile belong to the same batch. Only one call ends it.
				if (unfinished.load() != 0 || stopped.load() || !batchRuns.exchange(false))
					return;
				// One may have seen the batch just before it ended, and then it goes on. One that came after has started the next.
			} while (unfinished.load() != 0 && !batchRuns.exchange(true));
			const auto progress = GetProgress();
			logger::info("Compilation completed in {}: {} tasks", Util::FormatDuration(progress.milliseconds), progress.done);
			Util::FinishShaderStoreBatch("shader compilation");
			// The workers are free from here until the game's data has loaded.
			globals::features::drawcallLimitFix.PreparePipelineStages();
#ifdef DEVBENCH_BRIDGE_ENABLED
			if (auto* dvb = DevBenchAPI::GetDevBenchInterface001()) {
				const nlohmann::json payload{
					{ "completedTasks", progress.done },
					{ "totalTasks", progress.total },
					{ "durationMs", progress.milliseconds },
				};
				const std::string dumped = payload.dump();
				dvb->EmitEvent("communityshaders.shaderRecompiled", dumped.c_str());
			}
#endif
		}

		void Remove()
		{
			batchEnd.store(Now(), std::memory_order_relaxed);
			if (unfinished.fetch_sub(1) == 1)
				(void)RenderGraph::Frame::Detach(RenderGraph::Frame::Executor::Background, "CS startup stages done", &FinishBatch);
		}

		void Drain()
		{
			for (std::function<void()> ask;;) {
				// Before open is read, so either Close sees the ask or the ask sees Close.
				asking.store(true);
				const bool taken = open.load() && stagesInFlight.load() < MostInFlight() && Asks().TryPop(ask);
				if (taken) {
					try {
						if (!stopped.load())
							ask();
					} catch (const std::exception& e) {
						logger::warn("A startup stage request failed: {}", e.what());
					}
				}
				asking.store(false);
				if (!taken)
					return;
				// From here the stages it started count in its place.
				total.fetch_sub(1, std::memory_order_relaxed);
				Remove();
			}
		}
	}

	void Queue(std::function<void()> a_ask)
	{
		Add();
		Asks().Push(std::move(a_ask));
		Wake();
	}

	void Begin()
	{
		stagesInFlight.fetch_add(1);
		Add();
	}

	void End()
	{
		if (stagesInFlight.fetch_sub(1) == MostInFlight())
			Wake();
		Remove();
	}

	void Open()
	{
		open.store(true);
		Wake();
	}

	bool Close()
	{
		open.store(false);
		return !asking.load();
	}

	void Stop()
	{
		if (const auto left = unfinished.load())
			logger::info("Stopping {} remaining shader compilation tasks", left);
		stopped.store(true);
		Open();
	}

	Progress GetProgress()
	{
		// What is left first, so done never passes total.
		const auto left = unfinished.load();
		const auto all = total.load();
		Progress progress{ .done = all > left ? all - left : 0, .total = all, .busy = left != 0 && !stopped.load() };
		if (const auto start = batchStart.load(std::memory_order_relaxed))
			progress.milliseconds = Milliseconds(start, left ? Now() : batchEnd.load(std::memory_order_relaxed));
		return progress;
	}
}
