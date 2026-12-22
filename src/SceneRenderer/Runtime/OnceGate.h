#pragma once

#include <atomic>
#include <functional>
#include <utility>

namespace SceneRenderer
{
	/**
	 * @brief Opens once and stays open. What waits for it runs in the order it came, on the thread that opens it, or at once when it is
	 * open. Lock-free: no thread waits for another.
	 */
	class OnceGate
	{
	public:
		OnceGate() = default;
		OnceGate(const OnceGate&) = delete;
		OnceGate& operator=(const OnceGate&) = delete;
		~OnceGate()
		{
			for (auto* waiter = head.load(std::memory_order_acquire); waiter && waiter != &open;)
				delete std::exchange(waiter, waiter->next);
		}

		bool IsOpen() const { return head.load(std::memory_order_acquire) == &open; }

		/** @brief Any thread. */
		void Then(std::function<void()> a_then)
		{
			auto* waiter = new Waiter{ std::move(a_then), head.load(std::memory_order_acquire) };
			do {
				if (waiter->next == &open) {
					const auto then = std::move(waiter->then);
					delete waiter;
					then();
					return;
				}
			} while (!head.compare_exchange_weak(waiter->next, waiter, std::memory_order_acq_rel, std::memory_order_acquire));
		}

		/** @brief One thread, once. */
		void Open()
		{
			Waiter* first = nullptr;
			for (auto* waiter = head.exchange(&open, std::memory_order_acq_rel); waiter && waiter != &open;) {
				auto* const next = std::exchange(waiter->next, first);
				first = std::exchange(waiter, next);
			}
			while (first) {
				first->then();
				delete std::exchange(first, first->next);
			}
		}

	private:
		struct Waiter
		{
			std::function<void()> then;
			Waiter* next = nullptr;
		};
		Waiter open;  // only its address is used: head points at it once the gate is open
		std::atomic<Waiter*> head{ nullptr };
	};
}
