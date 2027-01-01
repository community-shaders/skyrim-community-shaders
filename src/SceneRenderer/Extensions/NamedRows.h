#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <unordered_set>
#include <utility>
#include <vector>

namespace SceneRenderer::Api
{
	/**
	 * @brief Gives out the rows of a row set that a shading field's values name (ShadingFieldContribution::rowsOf). Only the captures' thread.
	 *
	 * The GPU does not check a row that a value names, so a row is given out only below the room: the demand that the adopted scene's buffers
	 * were sized from. The demand never falls, so every scene adopted later holds the row too. Without room the slot keeps what it has and
	 * asks again at the next capture, and the demand counts what was refused, so the next scene has a row for it.
	 *
	 * A render draws its own ticket's shading rows, but the row set its upload sends can already hold a later ticket's. So a released row
	 * gets new contents only once every upload draws values that no longer name it.
	 */
	class NamedRows
	{
	public:
		/** @brief The demand before the first capture. */
		static constexpr std::uint32_t kFirstDemand = 32;

		/**
		 * @brief At a capture's start.
		 * @param a_sample The sampling job of this capture's values. They and later ones do not name the rows released before.
		 * @param a_settled Every upload from now on draws this sampling job's values or later ones.
		 * @param a_room The demand that the adopted scene was made for.
		 */
		void Begin(std::uint64_t a_sample, std::uint64_t a_settled, std::uint32_t a_room)
		{
			for (const auto row : released)
				waiting.emplace_back(a_sample, row);
			released.clear();
			for (; !waiting.empty() && waiting.front().first <= a_settled; waiting.pop_front())
				ready.push_back(waiting.front().second);
			room = a_room;
			refused.clear();
		}
		/** @brief No value put from now on names a_row. */
		void Release(std::uint32_t a_row) { released.push_back(a_row); }
		/** @brief A row for what a_key names, or nullopt when there is no room. Several slots that ask with one key count as one row. */
		std::optional<std::uint32_t> Take(std::uint64_t a_key)
		{
			if (!ready.empty()) {
				const auto row = ready.back();
				ready.pop_back();
				return row;
			}
			if (rows < room)
				return rows++;
			refused.insert(a_key);
			return std::nullopt;
		}
		/** @brief The rows made so far, with row 0, which names nothing. */
		std::uint32_t Rows() const { return rows; }
		/** @brief The rows to size the next scene for. It moves in steps, since each move makes a new revision. */
		std::uint32_t Demand()
		{
			const auto wanted = rows + static_cast<std::uint32_t>(refused.size());
			if (wanted + wanted / 4 > demand)
				demand = wanted + wanted / 2;
			return demand;
		}
		std::size_t Refused() const { return refused.size(); }
		std::size_t Free() const { return released.size() + waiting.size() + ready.size(); }

	private:
		std::vector<std::uint32_t> released, ready;
		std::deque<std::pair<std::uint64_t, std::uint32_t>> waiting;  // by the first sampling job whose values do not name the row
		std::unordered_set<std::uint64_t> refused;                    // this capture's
		std::uint32_t rows = 1, room = 0, demand = kFirstDemand;
	};
}
