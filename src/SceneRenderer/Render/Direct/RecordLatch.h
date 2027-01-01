#pragma once

#include <cstdint>
#include <functional>
#include <mutex>
#include <utility>
#include <vector>

namespace SceneRenderer::Direct::detail
{
	/** @brief Opens once the expected arrivals (one at first) are in, then runs what waited, on the thread that brought the last. Thread-safe. */
	class RecordLatch
	{
	public:
		/** @brief Before the latch opens. */
		void Expect(std::uint32_t a_count)
		{
			std::scoped_lock guard(lock);
			if (!open)
				pending += a_count;
		}
		void Arrive()
		{
			OpenIf([this] { return --pending == 0; });
		}
		/** @brief Whatever is still expected. */
		void Open()
		{
			OpenIf([] { return true; });
		}
		/** @brief Runs a_then once the latch is open, at once if it is. */
		void Then(std::function<void()> a_then)
		{
			{
				std::scoped_lock guard(lock);
				if (!open) {
					waiters.push_back(std::move(a_then));
					return;
				}
			}
			a_then();
		}

	private:
		template <class Opens>
		void OpenIf(Opens&& a_opens)
		{
			std::vector<std::function<void()>> ready;
			{
				std::scoped_lock guard(lock);
				if (open || !a_opens())
					return;
				open = true;
				ready.swap(waiters);
			}
			// Outside the lock: a waiter may use this latch or bring another one's arrival.
			for (auto& then : ready)
				then();
		}

		std::mutex lock;
		std::uint32_t pending = 1;
		bool open = false;
		std::vector<std::function<void()>> waiters;
	};
}
