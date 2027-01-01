#pragma once

#include <cstdint>

namespace Snapshot
{
	/** @brief A count of one kind of step. Its own type, since the kinds advance apart. Seconds never follow from a count. */
	template <class Kind>
	struct Tick
	{
		std::uint64_t value = 0;

		friend constexpr bool operator==(const Tick&, const Tick&) = default;
		constexpr std::uint64_t Since(Tick a_older) const { return value - a_older.value; }
	};

	/** @brief A game update, by its snapshot's id. */
	using UpdateTick = Tick<struct UpdateKind>;
	/** @brief A render frame (RenderIdentity). */
	using RenderTick = Tick<struct RenderKind>;
	/** @brief A step of the simulation (Simulation::NpcGeneration). */
	using LaneStep = Tick<struct LaneKind>;
}
