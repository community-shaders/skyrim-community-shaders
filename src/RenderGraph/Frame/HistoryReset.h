#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <utility>

namespace RenderGraph::Frame
{
	/**
	* @brief Whether the next run of a pass that blends with its own last output must start that history again. A reset stays wanted until a
	* run has made it. Unlike TemporalHistory, a frame without a run does not end the history, so it survives a paused menu; a frame that
	* draws the world without the pass calls Stale. Render owner, but any thread may serve an Order and let it go.
	*/
	class HistoryReset
	{
	public:
		/** @brief What else must be the same for the history to fit. */
		using Key = std::array<std::uint32_t, 4>;

		/** @brief One run's reset. If it goes away unserved, the reset is wanted again. */
		class Order
		{
		public:
			explicit Order(std::shared_ptr<std::atomic<bool>> a_missed) :
				missed(std::move(a_missed)) {}
			~Order()
			{
				if (!served.load(std::memory_order_acquire))
					missed->store(true, std::memory_order_release);
			}
			Order(const Order&) = delete;
			Order& operator=(const Order&) = delete;

			void Served() { served.store(true, std::memory_order_release); }

		private:
			std::shared_ptr<std::atomic<bool>> missed;
			std::atomic<bool> served{ false };
		};

		/** @brief For a run made now: the reset it must make, or null when it blends with its last output. a_breaks is State::HistoryBreaks. */
		std::shared_ptr<Order> Next(const Key& a_key, std::uint32_t a_breaks)
		{
			const Stamp stamp{ a_key, a_breaks };
			const bool lost = missed->exchange(false, std::memory_order_acq_rel);
			if (last == stamp && !lost)
				return nullptr;
			last = stamp;
			return std::make_shared<Order>(missed);
		}

		/** @brief The world was drawn without the pass, so its last output is of an older view. */
		void Stale() { last.reset(); }

	private:
		struct Stamp
		{
			Key key{};
			std::uint32_t breaks = 0;
			bool operator==(const Stamp&) const = default;
		};

		std::optional<Stamp> last;
		std::shared_ptr<std::atomic<bool>> missed = std::make_shared<std::atomic<bool>>(false);
	};
}
