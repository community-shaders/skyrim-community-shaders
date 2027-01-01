#pragma once

// The order of a change that reaches the scene pass as two pushes. No engine types: the CPU tests compile it.

#include "Utils/WhileHeld.h"

#include <cstdint>
#include <utility>
#include <vector>

namespace SceneRenderer::ChangeOrder
{
	/**
	 * @brief The record on the scene's stack first, then the key that names it. A pass uses a key up, so a key taken without its record would
	 * leave the object classified by its old values until its next write.
	 */
	template <class PushRecord, class PushKey>
	void Push(PushRecord&& a_record, PushKey&& a_key)
	{
		std::forward<PushRecord>(a_record)();
		std::forward<PushKey>(a_key)();
	}

	/**
	 * @brief Numbered before a_read reads. Two threads can write one field and push in either order, and the higher number stays, which an older
	 * value could get if numbered after the read. Hold keeps the number open until the push, so nobody takes it for one that has arrived.
	 * a_abandoned() when an exception ends the read or the push.
	 */
	template <class Hold, class Number, class Read, class PushValue, class Abandoned = Util::Nothing>
	void PushNumbered(Number&& a_number, Read&& a_read, PushValue&& a_push, Abandoned&& a_abandoned = {})
	{
		Util::WhileHeld([] { return Hold(); },
			[&](const Hold&) {
				const std::uint64_t number = a_number();
				std::forward<PushValue>(a_push)(std::forward<Read>(a_read)(), number);
			},
			a_abandoned);
	}

	/**
	 * @brief After the store of a write: a_mark() for the loaded captures (LoadedCapture.h), then PushNumbered. An attach takes its number, then
	 * looks for marks. So a write that it doesn't see marked has the higher number and is applied after it.
	 */
	template <class Hold, class Mark, class Number, class Read, class PushValue, class Abandoned = Util::Nothing>
	void PushWrite(Mark&& a_mark, Number&& a_number, Read&& a_read, PushValue&& a_push, Abandoned&& a_abandoned = {})
	{
		std::forward<Mark>(a_mark)();
		PushNumbered<Hold>(std::forward<Number>(a_number), std::forward<Read>(a_read), std::forward<PushValue>(a_push), std::forward<Abandoned>(a_abandoned));
	}

	/**
	 * @brief Drains the keys, then the records, whose drain's result it returns. A record is pushed before its key, so the record of every key
	 * taken is in this pass or an earlier one. The records' queue must show every finished push (a stack, not an EventQueue).
	 */
	template <class DrainKeys, class DrainRecords>
	decltype(auto) Drain(DrainKeys&& a_keys, DrainRecords&& a_records)
	{
		std::forward<DrainKeys>(a_keys)();
		return std::forward<DrainRecords>(a_records)();
	}

	/**
	 * @brief Values for records that other threads read before the value was stored and may push only after it. Records are numbered before
	 * their reads and values after their store, by one counter, so only records with a lower number can lack a value. One thread.
	 */
	template <class T>
	class LateValues
	{
	public:
		void Add(T a_value, std::uint64_t a_sequence) { values.push_back({ std::move(a_value), a_sequence }); }

		/** @brief For the records taken so far. Then drops values that no record can still need: every one numbered below a_floor has been taken. */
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
