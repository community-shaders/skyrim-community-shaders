#pragma once

// The order of a change that reaches the scene pass as two pushes. No engine types: the CPU tests compile it.

#include <utility>

namespace DCLF::ChangeOrder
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
}
