#pragma once

// Captures that must reach the scene work no later than the event that needs them. No engine types: the CPU tests compile it.

#include <atomic>
#include <cstddef>
#include <utility>

namespace SceneRenderer
{
	/**
	 * @brief Values pushed by any thread, for one consumer. A push that has returned is seen by every later Drain, whatever the other
	 * threads are doing. So a thread that pushes a value here and then an event on SceneTracker's stack is sure that the pass which takes
	 * the event and then drains this finds the value. A ring of claimed cells (EventQueue) does not give that: its drain stops at a cell
	 * another thread has claimed and not filled, and the finished pushes behind it wait for the next drain.
	 *
	 * Lives as long as the process: what is left at its end is not destroyed, because nothing may release engine objects then.
	 */
	template <class T>
	class PushStack
	{
	public:
		PushStack() = default;
		PushStack(const PushStack&) = delete;
		PushStack& operator=(const PushStack&) = delete;

		/** @brief Any thread. */
		void Push(T a_value)
		{
			auto* node = new Node{ std::move(a_value), head.load(std::memory_order_relaxed) };
			while (!head.compare_exchange_weak(node->next, node, std::memory_order_release, std::memory_order_relaxed)) {
			}
		}

		/** @brief The consumer. Visits every value pushed before the call, in push order, and returns how many. */
		template <class Visit>
		std::size_t Drain(Visit&& a_visit)
		{
			Node* oldest = nullptr;
			for (auto* node = head.exchange(nullptr, std::memory_order_acquire); node;) {
				auto* next = std::exchange(node->next, oldest);
				oldest = std::exchange(node, next);
			}
			std::size_t count = 0;
			for (; oldest; ++count) {
				a_visit(std::move(oldest->value));
				delete std::exchange(oldest, oldest->next);
			}
			return count;
		}

	private:
		struct Node
		{
			T value;
			Node* next;
		};
		std::atomic<Node*> head{ nullptr };
	};
}
