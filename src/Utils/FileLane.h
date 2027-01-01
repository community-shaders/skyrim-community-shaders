#pragma once

#include "RenderGraph/Async/Lanes.h"

#include <atomic>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace Util
{
	/**
	 * @brief One owner's file work, off the game and render threads. Jobs run one at a time in the order they were posted, so a read
	 * posted after a save reads what the save wrote. Make it on first use and never destroy it: a job may still run while the process
	 * ends. Jobs must not throw. They may use WIC.
	 */
	class FileLane
	{
	public:
		explicit FileLane(std::string_view a_name);

		/** @brief Any thread. Runs a_job on a worker. */
		void Post(std::function<void()> a_job);

		/** @brief Any thread. Post for a job that writes a player's file: the game's exit waits for it (FinishSaves). */
		void PostSave(std::function<void()> a_job);

		/** @brief Main thread, as the game closes and while the workers still run: waits until every lane's posted saves are written. */
		static void FinishSaves();

	private:
		RenderGraph::Frame::JobLane<std::function<void()>> lane;
	};

	/** @brief The lane for the lists and pictures the menu and the CS editor show. Any thread. */
	FileLane& MenuFiles();

	/**
	 * @brief The newest read one owner asked for. The owner calls everything here from one thread side. A read that a newer one
	 * replaced is skipped or its result is dropped.
	 */
	template <class T>
	class FileRead
	{
	public:
		/** @brief Runs a_read on a_lane. It gets everything it needs by value. */
		void Start(FileLane& a_lane, std::function<T()> a_read)
		{
			auto next = std::make_shared<Result>();
			a_lane.Post([next, read = std::move(a_read)] {
				// Only this job holds it: a newer read replaced it.
				if (next.use_count() == 1)
					return;
				next->value = read();
				next->done.store(true, std::memory_order_release);
			});
			newest = std::move(next);
		}

		/** @brief A read is under way, or its result was not taken yet. */
		bool Pending() const { return newest != nullptr; }

		/** @brief The finished read's result, once. */
		std::optional<T> Take()
		{
			if (!newest || !newest->done.load(std::memory_order_acquire))
				return std::nullopt;
			std::optional<T> value(std::move(newest->value));
			newest.reset();
			return value;
		}

		/** @brief Drops the read and its result. */
		void Cancel() { newest.reset(); }

	private:
		struct Result
		{
			T value{};
			std::atomic<bool> done{ false };
		};
		std::shared_ptr<Result> newest;
	};
}
