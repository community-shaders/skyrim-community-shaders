#include "RenderGraph/Async/Executor.h"

#include "RenderGraph/Fatal.h"

#include <exception>
#include <mutex>
#include <stdexcept>

namespace RenderGraph::Frame
{
	namespace
	{
		struct Shared
		{
			const TSF_Api* api = nullptr;
			TSF_Client client = nullptr;
			TSF_Lane coordinator = nullptr, scene = nullptr;
		};
		std::atomic<const Shared*> g_shared{ nullptr };

		class GroupScope final : public org::async::TaskScope
		{
		public:
			GroupScope(const TSF_Api& a_api, TSF_Group a_group) :
				api(a_api), group(a_group) {}
			~GroupScope() override { api.ReleaseGroup(group); }
			GroupScope(const GroupScope&) = delete;
			GroupScope& operator=(const GroupScope&) = delete;

			bool StopRequested() const noexcept override { return api.IsGroupCancelled(group) != 0; }
			void Cancel() noexcept override { api.CancelGroup(group); }
			void Wait() const override
			{
				if (api.WaitGroup(group, 0, TSF_WAIT_FOREVER) != TSF_OK)
					throw std::logic_error("a scheduler's jobs cannot wait on its scopes");
				std::exception_ptr error;
				{
					std::lock_guard lock(failureMutex);
					error = failure;
				}
				if (error)
					std::rethrow_exception(error);
			}

			void Failed(std::exception_ptr a_error)
			{
				std::lock_guard lock(failureMutex);
				if (!failure)
					failure = std::move(a_error);
			}
			TSF_Group Group() const { return group; }

		private:
			const TSF_Api& api;
			TSF_Group group;
			mutable std::mutex failureMutex;
			std::exception_ptr failure;  // the first, written when a job throws and read by Wait
		};

		struct Job
		{
			org::async::GraphScheduler::Task task;
			std::shared_ptr<GroupScope> scope;

			static std::int32_t Run(void* a_user)
			{
				auto& job = *static_cast<Job*>(a_user);
				try {
					job.task({ [scope = job.scope] { return scope->StopRequested(); } });
					return 0;
				} catch (...) {
					job.scope->Failed(std::current_exception());
					return 1;
				}
			}
			// The captures go before the group counts the job as finished.
			static void Finish(void* a_user, std::uint32_t) { delete static_cast<Job*>(a_user); }
		};

		TSF_ThreadInfo Thread(const Shared& a_shared) noexcept
		{
			TSF_ThreadInfo info{ .size = sizeof(TSF_ThreadInfo), .slot = TSF_NO_SLOT };
			a_shared.api->GetThreadInfo(&info);
			return info;
		}
	}

	Executor::Executor(const TSF_Api& a_api, TSF_Client a_client) :
		api(a_api), client(a_client)
	{
		const TSF_LaneDesc lane{ sizeof(TSF_LaneDesc), TSF_CLASS_FRAME, TSF_LANE_RESERVED, 0 };
		budget.size = sizeof(budget);
		if (api.CreateLane(client, &lane, &coordinator) != TSF_OK || api.CreateLane(client, &lane, &scene) != TSF_OK || api.GetBudget(&budget) != TSF_OK)
			RenderGraph::Fatal("scheduler", "the shared task scheduler refused CS's lanes");
		g_shared.store(new Shared{ &api, client, coordinator, scene }, std::memory_order_release);
	}

	org::async::Scope Executor::CreateScope(std::string_view)
	{
		TSF_Group group = nullptr;
		if (const auto result = api.CreateGroup(client, TSF_GROUP_NO_HELP, &group); result != TSF_OK)
			RenderGraph::Fatal("scheduler", fmt::format("the shared task scheduler refused a scope ({})", result));
		return std::make_shared<GroupScope>(api, group);
	}

	bool Executor::Submit(const org::async::Scope& a_scope, TSF_Class a_class, TSF_Lane a_lane, std::chrono::steady_clock::duration a_delay, Task a_task)
	{
		auto scope = std::dynamic_pointer_cast<GroupScope>(a_scope);
		if (!scope || !a_task)
			return false;
		const auto delay = std::chrono::duration_cast<std::chrono::nanoseconds>(a_delay).count();
		const auto group = scope->Group();
		auto job = std::make_unique<Job>(std::move(a_task), std::move(scope));
		const TSF_TaskDesc desc{
			.size = sizeof(TSF_TaskDesc),
			.taskClass = a_class,
			.run = &Job::Run,
			.finish = &Job::Finish,
			.user = job.get(),
			.delayNs = delay > 0 ? static_cast<std::uint64_t>(delay) : 0,
			.group = group,
			.after = nullptr,
			.lane = a_lane,
		};
		// The task may be over before Submit returns.
		auto* handed = job.release();
		if (api.Submit(client, &desc) == TSF_OK)
			return true;
		delete handed;
		return false;
	}

	bool Executor::Dispatch(const org::async::Scope& a_scope, org::async::TaskClass a_class, org::async::TaskDispatch, std::string_view a_name, Task a_task,
		org::async::TaskTraceMetadata)
	{
		return DispatchAfter(a_scope, {}, a_class, a_name, std::move(a_task));
	}

	bool Executor::DispatchAfter(const org::async::Scope& a_scope, std::chrono::steady_clock::duration a_delay, org::async::TaskClass a_class, std::string_view, Task a_task)
	{
		if (a_class.lane != 0)
			return false;
		switch (a_class.domain) {
		case Coordinator.domain:
			return Submit(a_scope, TSF_CLASS_FRAME, coordinator, a_delay, std::move(a_task));
		case Scene.domain:
			return Submit(a_scope, TSF_CLASS_FRAME, scene, a_delay, std::move(a_task));
		case Preparation.domain:
			return Submit(a_scope, TSF_CLASS_NORMAL, nullptr, a_delay, std::move(a_task));
		case Streaming.domain:
			return Submit(a_scope, TSF_CLASS_BLOCKING, nullptr, a_delay, std::move(a_task));
		case Background.domain:
			return Submit(a_scope, TSF_CLASS_BACKGROUND, nullptr, a_delay, std::move(a_task));
		default:
			return false;
		}
	}

	bool Executor::DispatchFrameCritical(const org::async::Scope& a_scope, std::string_view, Task a_task)
	{
		return Submit(a_scope, TSF_CLASS_FRAME, nullptr, {}, std::move(a_task));
	}

	void Executor::ParallelFor(std::string_view a_name, std::size_t a_count, std::size_t a_grain, const std::function<void(std::size_t, std::size_t)>& a_body,
		LoopLimits a_limits)
	{
		if (!a_count)
			return;
		struct Call
		{
			const std::function<void(std::size_t, std::size_t)>& body;
			std::mutex mutex;
			std::exception_ptr failure;

			static void Chunk(std::uint64_t a_begin, std::uint64_t a_end, void* a_user)
			{
				auto& call = *static_cast<Call*>(a_user);
				try {
					call.body(static_cast<std::size_t>(a_begin), static_cast<std::size_t>(a_end));
				} catch (...) {
					std::lock_guard lock(call.mutex);
					if (!call.failure)
						call.failure = std::current_exception();
				}
			}
		} call{ a_body, {}, {} };
		if (a_limits.normalPriority || a_limits.maxWorkers < budget.workers) {
			const std::size_t grain = std::max<std::size_t>(a_grain, 1);
			for (std::size_t begin = 0; begin < a_count; begin += std::min(grain, a_count - begin))
				Call::Chunk(begin, begin + std::min(grain, a_count - begin), &call);
		} else {
			std::array<char, 128> name{};
			a_name.copy(name.data(), name.size() - 1);
			if (const auto result = api.ParallelFor(client, a_name.empty() ? "CS" : name.data(), a_count, a_grain, &Call::Chunk, &call); result != TSF_OK)
				RenderGraph::Fatal("scheduler", fmt::format("the shared task scheduler refused the loop {} ({})", a_name, result));
		}
		if (call.failure)
			std::rethrow_exception(call.failure);
	}

	void Executor::SetBackgroundWide(bool a_wide)
	{
		if (wide.exchange(a_wide, std::memory_order_relaxed) != static_cast<int>(a_wide))
			api.SetBackgroundWide(client, a_wide);
	}

	unsigned Executor::BackgroundLimit() const noexcept
	{
		TSF_Budget now{ .size = sizeof(TSF_Budget) };
		return api.GetBudget(&now) == TSF_OK ? now.backgroundNow : 1u;
	}

	unsigned Executor::Workers(std::uint32_t a_domain) const noexcept
	{
		switch (a_domain) {
		case Preparation.domain:
			return budget.concurrency[TSF_CLASS_NORMAL];
		case Streaming.domain:
			return budget.concurrency[TSF_CLASS_BLOCKING];
		case Background.domain:
			return budget.concurrency[TSF_CLASS_BACKGROUND];
		default:
			return a_domain < kDomains ? 1u : 0u;
		}
	}

	Executor::Statistics Executor::GetStatistics() const
	{
		TSF_Statistics from{ .size = sizeof(TSF_Statistics) };
		Statistics to;
		for (auto* sizes : { &to.queued, &to.active, &to.highWater })
			sizes->resize(kRows);
		for (auto* counts : { &to.runs, &to.runNanoseconds, &to.waitNanoseconds, &to.maxWaitNanoseconds, &to.runnerStarts })
			counts->resize(kRows);
		if (api.GetStatistics(&from) != TSF_OK)
			return to;
		to.accepted = from.accepted;
		to.completed = from.completed;
		to.cancelled = from.cancelled;
		to.rejected = from.rejected;
		to.failed = from.failed;
		static_assert(std::extent_v<decltype(from.externalSubmits)> == kEnqueueBuckets);
		std::ranges::copy(from.externalSubmits, to.externalEnqueues.begin());
		to.maxExternalEnqueueNanoseconds = from.maxExternalSubmitNs;
		to.hostPreparationJobs = from.hostNormalTasks;
		to.hostPreparationNanoseconds = from.hostNormalNs;
		to.workerBusyNanoseconds = from.workerBusyNs;
		to.hostJobNanoseconds = from.hostEngineNs;
		static constexpr std::pair<std::uint32_t, std::size_t> kFrom[] = { { TSF_CLASS_FRAME, kFrameCriticalRow }, { TSF_CLASS_NORMAL, Preparation.domain },
			{ TSF_CLASS_BACKGROUND, Background.domain }, { TSF_CLASS_BLOCKING, Streaming.domain }, { TSF_ROW_RESERVED_LANE_0, Coordinator.domain },
			{ TSF_ROW_RESERVED_LANE_1, Scene.domain }, { TSF_ROW_ENGINE_JOBS, kHostJobRow } };
		for (const auto& [index, row] : kFrom) {
			const auto& counts = from.rows[index];
			to.queued[row] = counts.queued;
			to.active[row] = counts.active;
			to.highWater[row] = counts.highWater;
			to.runs[row] = counts.runs;
			to.runNanoseconds[row] = counts.runNs;
			to.waitNanoseconds[row] = counts.waitNs;
			to.maxWaitNanoseconds[row] = counts.maxWaitNs;
			to.runnerStarts[row] = counts.workerCalls;
		}
		return to;
	}

	std::vector<Executor::ParallelForStatistics> Executor::GetParallelForStatistics(bool a_takePeaks) const
	{
		std::vector<ParallelForStatistics> loops;
		api.EnumerateLoops(
			a_takePeaks, [](const TSF_LoopStatistics* a_loop, void* a_user) {
				static_cast<std::vector<ParallelForStatistics>*>(a_user)->push_back({ .name = a_loop->name,
					.calls = a_loop->calls,
					.chunks = a_loop->chunks,
					.helperChunks = a_loop->helperChunks,
					.blocked = a_loop->blocked,
					.blockedNanoseconds = a_loop->blockedNs,
					.maxBlockedNanoseconds = a_loop->maxBlockedNs });
			},
			&loops);
		return loops;
	}

	std::optional<unsigned> Executor::CurrentArenaSlot() noexcept
	{
		const auto* shared = g_shared.load(std::memory_order_acquire);
		const auto slot = shared ? Thread(*shared).slot : TSF_NO_SLOT;
		return slot == TSF_NO_SLOT ? std::nullopt : std::optional<unsigned>(slot);
	}

	bool Executor::OnSchedulerThread() noexcept
	{
		const auto* shared = g_shared.load(std::memory_order_acquire);
		return shared && (Thread(*shared).flags & TSF_THREAD_SCHEDULER);
	}

	std::optional<org::async::TaskClass> Executor::CurrentClass() noexcept
	{
		const auto* shared = g_shared.load(std::memory_order_acquire);
		if (!shared)
			return std::nullopt;
		const auto info = Thread(*shared);
		if (!(info.flags & TSF_THREAD_TASK) || info.client != shared->client)
			return std::nullopt;
		if (info.lane)
			return info.lane == shared->coordinator ? Coordinator : info.lane == shared->scene ? Scene :
			                                                                                     std::optional<org::async::TaskClass>{};
		switch (info.taskClass) {
		case TSF_CLASS_NORMAL:
			return Preparation;
		case TSF_CLASS_BACKGROUND:
			return Background;
		case TSF_CLASS_BLOCKING:
			return Streaming;
		default:
			return std::nullopt;
		}
	}
}
