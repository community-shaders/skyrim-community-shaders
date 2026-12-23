#pragma once

#include "Globals.h"
#include "RenderGraph/FrameClock.h"
#include "Snapshot/Publication.h"
#include "State.h"

#include <array>
#include <cstdint>
#include <optional>

namespace RenderGraph::Frame
{
	/** @brief What a history's producer runs once per. A step without a run ends the history. */
	enum class HistoryClock : std::uint8_t
	{
		Render,      // every render frame
		GameUpdate,  // the first render of a game update, as the water reflection's faces: a repeat of a snapshot is no gap
	};

	/**
	* @brief Whether what a temporal pass wrote in its last run can be blended into this one. It can't before the first run, after a step of
	* the producer's clock without a run, after a history break (State::HistoryBreaks: a cut, a teleport, a load, a requested reset) and when
	* the key changed. The producer asks Valid before its run and calls Written once the run is sure to write.
	*
	* It says nothing about the memory: a versioned resource that got a new version also needs Revision::Adopted().Written, or its size in the key.
	* Render owner.
	*/
	class TemporalHistory
	{
	public:
		/** @brief What else must be the same for the history to fit: a size, the inputs' flags, a count of reset requests. */
		using Key = std::array<std::uint32_t, 4>;

		TemporalHistory() = default;
		explicit TemporalHistory(HistoryClock a_clock) :
			clock(a_clock) {}

		bool Valid(const Key& a_key = {}) const
		{
			// A second run in one step still finds the previous one's output.
			return written && written->breaks == ::globals::state->HistoryBreaks() && written->key == a_key && Step() - written->step <= 1;
		}

		void Written(const Key& a_key = {}) { written = Stamp{ Step(), ::globals::state->HistoryBreaks(), a_key }; }

		/** @brief The history holds nothing to blend with until the next Written. */
		void Clear() { written.reset(); }

	private:
		struct Stamp
		{
			std::uint64_t step = 0;
			std::uint32_t breaks = 0;
			Key key{};
		};

		std::uint64_t Step() const { return clock == HistoryClock::Render ? FrameClock::BeginFrame() : ::Snapshot::Render().adoptions; }

		HistoryClock clock = HistoryClock::Render;
		std::optional<Stamp> written;
	};
}
