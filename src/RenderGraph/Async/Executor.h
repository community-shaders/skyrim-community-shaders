#pragma once

#include <ORGModuleServices/Async/PoolScheduler.h>
#include <tsf/tsf.h>

#include <atomic>
#include <optional>

namespace RenderGraph::Frame
{
	/**
	 * @brief CS's executor (SharedExecutor in Lanes.h makes the one instance): OMS's pool scheduler over SSETaskSchedulingFramework, so CS, other
	 * plugins and Skyrim's job lists share one scheduler. The framework's provider may be another DLL's copy, so only its C API is used.
	 */
	class Executor final : public org::async::PoolScheduler
	{
	public:
		Executor(const TSF_Api& a_api, TSF_Client a_client);

		org::async::Scope CreateScope(std::string_view a_name) override;
		bool Dispatch(const org::async::Scope& a_scope, org::async::TaskClass a_class, org::async::TaskDispatch a_dispatch, std::string_view a_name, Task a_task,
			org::async::TaskTraceMetadata a_trace = {}) override;
		bool DispatchAfter(const org::async::Scope& a_scope, std::chrono::steady_clock::duration a_delay, org::async::TaskClass a_class, std::string_view a_name,
			Task a_task) override;
		bool DispatchFrameCritical(const org::async::Scope& a_scope, std::string_view a_name, Task a_task) override;

		/** @brief A loop with limits runs on the caller alone: the framework has none for its renderer. */
		void ParallelFor(std::string_view a_name, std::size_t a_count, std::size_t a_grain, const std::function<void(std::size_t, std::size_t)>& a_body,
			LoopLimits a_limits) override;
		using PoolScheduler::ParallelFor;

		void SetBackgroundWide(bool a_wide) override;
		unsigned BackgroundLimit() const noexcept override;
		unsigned Workers() const noexcept override { return budget.workers; }
		unsigned Workers(std::uint32_t a_domain) const noexcept override;
		unsigned FrameJobs() const noexcept override { return budget.concurrency[TSF_CLASS_FRAME]; }
		const TSF_Budget& Budget() const noexcept { return budget; }

		/** @brief The whole scheduler's counts, other plugins' tasks included. No occupancy samples. */
		Statistics GetStatistics() const override;
		std::vector<ParallelForStatistics> GetParallelForStatistics(bool a_takePeaks = false) const override;

		/** @brief The calling thread's slot in its job's class or its loop. One thread at a time holds a slot. */
		static std::optional<unsigned> CurrentArenaSlot() noexcept;
		static bool OnSchedulerThread() noexcept;
		/** @brief The class of the CS job the calling thread runs. Frame-critical jobs have none. */
		static std::optional<org::async::TaskClass> CurrentClass() noexcept;

	private:
		bool Submit(const org::async::Scope& a_scope, TSF_Class a_class, TSF_Lane a_lane, std::chrono::steady_clock::duration a_delay, Task a_task);

		const TSF_Api& api;
		TSF_Client client = nullptr;
		TSF_Lane coordinator = nullptr;
		TSF_Lane scene = nullptr;
		TSF_Budget budget{};
		std::atomic<int> wide{ -1 };  // the last word given, to skip the call while it stays the same
	};
}
