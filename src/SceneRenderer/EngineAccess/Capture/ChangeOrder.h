#pragma once

// The order of a change that reaches the scene pass as two pushes. No engine types: the CPU tests compile it.

#include <cstdint>
#include <utility>
#include <vector>

namespace SceneRenderer::ChangeOrder
{
	/**
	 * @brief Pushes one change: its record on the scene's stack, then the key that names it. A pass uses a key up, so a key taken
	 * without its record would leave the object classified by its old values until its next write.
	 */
	template <class PushRecord, class PushKey>
	void Push(PushRecord&& a_record, PushKey&& a_key)
	{
		std::forward<PushRecord>(a_record)();
		std::forward<PushKey>(a_key)();
	}

	/**
	 * @brief Drains a pass's changes: the keys, then the records, whose drain's result it returns. Every record whose key was taken was
	 * pushed before that key, so it is in this pass or an earlier one. A record whose key is not taken yet waits for nothing: its key
	 * comes with the next pass. The records' queue must show every finished push (a stack, not an EventQueue).
	 */
	template <class DrainKeys, class DrainRecords>
	decltype(auto) Drain(DrainKeys&& a_keys, DrainRecords&& a_records)
	{
		std::forward<DrainKeys>(a_keys)();
		return std::forward<DrainRecords>(a_records)();
	}

	/**
	 * @brief Values for records that other threads read before the value was stored and may push only after it: a record can arrive a
	 * pass later than its value. Records and values are numbered by one counter, a record before its reads and a value after its store,
	 * so only records with a lower number can lack it. One thread.
	 */
	template <class T>
	class LateValues
	{
	public:
		void Add(T a_value, std::uint64_t a_sequence) { values.push_back({ std::move(a_value), a_sequence }); }

		/**
		 * @brief Visits every value, for the records taken so far, then drops those that no record can still need: every record numbered
		 * below a_floor has been taken.
		 */
		template <class Visit>
		void Apply(std::uint64_t a_floor, Visit&& a_visit)
		{
			for (const auto& held : values)
				a_visit(held.value);
			std::erase_if(values, [&](const Held& a_held) { return a_held.sequence <= a_floor; });
		}

	private:
		struct Held
		{
			T value;
			std::uint64_t sequence;
		};
		std::vector<Held> values;
	};
}
