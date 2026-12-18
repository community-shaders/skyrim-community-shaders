#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <utility>

namespace SceneRenderer
{
	/**
	* @brief The order of the frame values' sampling and upload jobs. They run one at a time, so the rows they keep need no lock. A job takes its
	* place on the chain when it is dispatched, in kick order, except that an upload of an older ticket passes a sampling job that still waits:
	* a render's upload never waits for a newer update.
	*
	* A sampling job waits for two things, which may come in any order: its copy group has started, and its step's scene table is made.
	* Any thread. No engine types.
	*/
	class ValuesChain
	{
	public:
		/** @brief Dispatches the job with its place, the first being 1. Called under the chain's lock: it must only dispatch. */
		using Dispatch = std::function<void(std::uint64_t)>;

		enum class Condition : std::uint8_t
		{
			Group = 1,
			Table = 2
		};

		/** @brief Copy groups that had started before their job's scene table was made, and how long their jobs waited for it. */
		struct Waits
		{
			std::uint64_t count = 0, ns = 0, maxNs = 0;
		};

		void PushSampling(std::uint64_t a_seq, Dispatch a_dispatch) { Push({ true, kBoth, a_seq, {}, std::move(a_dispatch) }); }
		/** @brief a_ticketSample: the sampling job whose rows it sends. It waits for that one and the older ones. */
		void PushUpload(std::uint64_t a_ticketSample, Dispatch a_dispatch) { Push({ false, 0, a_ticketSample, {}, std::move(a_dispatch) }); }

		/** @brief One of sampling job a_seq's conditions holds now. False when no such job waits. */
		[[nodiscard]] bool Meet(std::uint64_t a_seq, Condition a_condition)
		{
			const std::scoped_lock guard(lock);
			const auto job = std::ranges::find_if(queue, [a_seq](const Job& a_job) { return a_job.sampling && a_job.seq == a_seq; });
			if (job == queue.end())
				return false;
			job->missing &= ~static_cast<std::uint8_t>(a_condition);
			if (a_condition == Condition::Group) {
				if (job->missing)
					job->groupStarted = std::chrono::steady_clock::now();
			} else if (!job->missing) {
				const auto waited = static_cast<std::uint64_t>(std::chrono::nanoseconds(std::chrono::steady_clock::now() - job->groupStarted).count());
				++waits.count;
				waits.ns += waited;
				waits.maxNs = (std::max)(waits.maxNs, waited);
			}
			Pump();
			return true;
		}

		/** @brief Since the last call. */
		[[nodiscard]] Waits TakeTableWaits()
		{
			const std::scoped_lock guard(lock);
			return std::exchange(waits, {});
		}

	private:
		static constexpr std::uint8_t kBoth = 3;
		struct Job
		{
			bool sampling;
			std::uint8_t missing;  // the conditions that don't hold yet
			std::uint64_t seq;     // a sampling job's own, or an upload's ticket's
			std::chrono::steady_clock::time_point groupStarted;
			Dispatch dispatch;
		};

		void Push(Job a_job)
		{
			const std::scoped_lock guard(lock);
			queue.push_back(std::move(a_job));
			Pump();
		}

		/** @brief Dispatches what may run, in kick order. The lock held. */
		void Pump()
		{
			std::optional<std::uint64_t> waiting;  // the oldest sampling job that waits: every later one waits behind it
			bool uploadHeld = false;               // an upload waits for it, so later uploads do too and keep their order
			for (auto it = queue.begin(); it != queue.end();) {
				const bool run = it->sampling ? (!it->missing && !waiting) : (!uploadHeld && (!waiting || it->seq < *waiting));
				if (!run) {
					if (it->sampling && !waiting)
						waiting = it->seq;
					uploadHeld = uploadHeld || !it->sampling;
					++it;
					continue;
				}
				it->dispatch(++placed);
				it = queue.erase(it);
			}
		}

		std::mutex lock;
		std::deque<Job> queue;     // in kick order
		std::uint64_t placed = 0;  // the last place given
		Waits waits;
	};
}
