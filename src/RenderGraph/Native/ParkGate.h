#pragma once

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <utility>

namespace RenderGraph::Engine::Native
{
	/**
	 * @brief Makes the render thread stand between two frames, so that another thread may render. `asked` means that a parker wants it to
	 * stand; only StartOrResume clears it. `parked` means that its last frame has ended; only the render thread changes it. Every
	 * parker waits for `parked`, and asks again if StartOrResume cleared `asked` in between. Any thread may Park.
	 */
	class ParkGate
	{
	public:
		/** @brief Main, after a routed publish: true, once, when the caller must create the render thread. */
		bool StartOrResume()
		{
			{
				const std::scoped_lock lock(mutex);
				if (!std::exchange(started, true)) {
					running.store(true, std::memory_order_release);
					return true;
				}
				asked = false;
			}
			changed.notify_all();
			return false;
		}

		/** @brief Whether there is nothing to wait for. */
		bool Stands() const
		{
			const std::scoped_lock lock(mutex);
			return !started || (asked && parked);
		}

		/** @brief Not on the render thread. Returns at once before that exists. */
		void Park()
		{
			std::unique_lock lock(mutex);
			WaitUntilStanding(lock);
		}

		/**
		 * @brief As the game closes: Park, but a thread that waits for the player in a dialog counts as standing, since the answer may never
		 * come. It stays in the dialog until EndClose.
		 */
		void ParkForClose()
		{
			std::unique_lock lock(mutex);
			closes = true;
			WaitUntilStanding(lock);
			closing = true;
		}

		void EndClose()
		{
			{
				const std::scoped_lock lock(mutex);
				closing = false;
			}
			changed.notify_all();
		}

		/** @brief Render thread, between frames. a_beforeStanding runs with the lock held. */
		template <class BeforeStanding>
		void StandIfAsked(BeforeStanding&& a_beforeStanding)
		{
			std::unique_lock lock(mutex);
			if (!asked)
				return;
			a_beforeStanding();
			parked = true;
			running.store(false, std::memory_order_release);
			changed.notify_all();
			changed.wait(lock, [&] { return !asked; });
			parked = false;
			running.store(true, std::memory_order_release);
		}

		/** @brief Render thread, around a dialog that waits for the player. */
		void EnterDialog()
		{
			{
				const std::scoped_lock lock(mutex);
				inDialog = true;
			}
			changed.notify_all();
		}

		void LeaveDialog()
		{
			std::unique_lock lock(mutex);
			changed.wait(lock, [&] { return !closing; });
			inDialog = false;
		}

		/** @brief Any thread. */
		bool Running() const { return running.load(std::memory_order_acquire); }

	private:
		void WaitUntilStanding(std::unique_lock<std::mutex>& a_lock)
		{
			if (!started)
				return;
			const auto stands = [&] { return parked || (inDialog && closes); };
			do {
				// Set before the test: a thread that stands and was told to go on finds it as it wakes, and stays.
				asked = true;
				changed.wait(a_lock, [&] { return stands() || !asked; });
			} while (!asked || !stands());
		}

		mutable std::mutex mutex;
		std::condition_variable changed;
		bool started = false;
		bool asked = false;
		bool parked = false;
		bool inDialog = false;
		bool closes = false;
		bool closing = false;  // between ParkForClose and EndClose
		std::atomic<bool> running{ false };
	};
}
