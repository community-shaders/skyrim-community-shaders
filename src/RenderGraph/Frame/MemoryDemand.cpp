#include "RenderGraph/Frame/MemoryDemand.h"

#include "RenderGraph/Frame/Variables.h"

#include <array>
#include <chrono>
#include <cstddef>
#include <mutex>
#include <utility>

namespace RenderGraph::Frame::MemoryDemand
{
	namespace
	{
		using Clock = std::chrono::steady_clock;

		// Long enough that a storm with rare strikes does not allocate for each of them.
		constexpr std::chrono::seconds kIdle{ 180 };
		// A loading screen hides the change, so only a use from just before it is spared.
		constexpr std::chrono::seconds kIdleLoading{ 1 };

		static_assert(static_cast<std::size_t>(Use::Count) <= 32);

		constexpr std::uint32_t BitOf(Use a_use) { return 1u << static_cast<std::uint32_t>(a_use); }

		struct State
		{
			std::mutex mutex;
			std::array<Clock::time_point, static_cast<std::size_t>(Use::Count)> wanted{};
			std::uint32_t demands = 0;
		};

		State& Get()
		{
			static State s_state;
			return s_state;
		}
	}

	void Want(Use a_use)
	{
		auto& state = Get();
		const std::lock_guard lock(state.mutex);
		state.wanted[static_cast<std::size_t>(a_use)] = Clock::now();
		if (state.demands & BitOf(a_use))
			return;
		state.demands |= BitOf(a_use);
		Vars::Set(Vars::MemoryDemands(), state.demands, "MemoryDemand: wanted");
	}

	bool Held(Use a_use)
	{
		return (Vars::Adopted(Vars::MemoryDemands()) & BitOf(a_use)) != 0;
	}

	bool Has(const Inputs& a_inputs, Use a_use)
	{
		return (a_inputs.Get(Vars::MemoryDemands()) & BitOf(a_use)) != 0;
	}

	Existence ExistsFor(Use a_use, Existence a_existence)
	{
		a_existence.dependencies.push_back(DependsOn(Vars::MemoryDemands()).front());
		a_existence.on = [bit = BitOf(a_use), on = std::move(a_existence.on)](const Inputs& a_inputs) {
			return (a_inputs.Get(Vars::MemoryDemands()) & bit) != 0 && (!on || on(a_inputs));
		};
		return a_existence;
	}

	void OnBegin(Kind a_kind)
	{
		auto& state = Get();
		const std::lock_guard lock(state.mutex);
		if (!state.demands)
			return;
		const auto now = Clock::now();
		const auto idle = a_kind == Kind::Loading ? kIdleLoading : kIdle;
		std::uint32_t kept = state.demands;
		for (std::size_t i = 0; i < state.wanted.size(); ++i)
			if (now - state.wanted[i] > idle)
				kept &= ~(1u << i);
		if (kept == state.demands)
			return;
		state.demands = kept;
		Vars::Set(Vars::MemoryDemands(), kept, "MemoryDemand: idle");
	}
}
