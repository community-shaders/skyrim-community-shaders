#pragma once

#include "ControlAPI.h"

#include <array>
#include <atomic>
#include <cstddef>

namespace CSMenuAPI
{
	template <std::size_t Count>
	class ControlRequests
	{
		static_assert(Count <= 32);

	public:
		void StartTracking() { tracking.store(true, std::memory_order_relaxed); }
		bool IsTracking() const { return tracking.load(std::memory_order_relaxed); }

		State GetState(Action action) const
		{
			const auto index = static_cast<std::size_t>(action);
			return index < Count ? snapshot[index].load(std::memory_order_relaxed) : State::Unavailable;
		}

		bool RequestActive(Action action, bool active)
		{
			if (GetState(action) == State::Unavailable)
				return false;
			requests[static_cast<std::size_t>(action)].store(active ? State::Active : State::Inactive, std::memory_order_relaxed);
			return true;
		}

		bool IsHotkeyEnabled(Action action) const
		{
			const auto index = static_cast<std::size_t>(action);
			return index < Count && !(disabled.load(std::memory_order_relaxed) & (std::uint32_t{ 1 } << index));
		}

		bool SetHotkeyEnabled(Action action, bool enabled)
		{
			const auto index = static_cast<std::size_t>(action);
			if (index >= Count)
				return false;
			const auto bit = std::uint32_t{ 1 } << index;
			if (enabled)
				disabled.fetch_and(~bit, std::memory_order_relaxed);
			else
				disabled.fetch_or(bit, std::memory_order_relaxed);
			return true;
		}

		State TakeRequest(std::size_t index)
		{
			return requests[index].exchange(State::Unavailable, std::memory_order_relaxed);
		}

		void Publish(std::size_t index, State state)
		{
			snapshot[index].store(state, std::memory_order_relaxed);
		}

	private:
		std::array<std::atomic<State>, Count> snapshot{};
		std::array<std::atomic<State>, Count> requests{};
		std::atomic<std::uint32_t> disabled{ 0 };
		std::atomic<bool> tracking{ false };
	};
}
