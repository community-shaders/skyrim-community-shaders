#pragma once

#include <ORGModuleServices/Async/LatestSlot.h>

#include <atomic>
#include <memory>
#include <type_traits>
#include <utility>

namespace RenderGraph::Frame
{
	/** @brief A slot's rule: each value stands alone, so one that nobody took may be lost. */
	struct WholeValue
	{};

	/**
	 * @brief A slot's rule: each value holds steps, events or changes since the one before. a_join(const T& a_older, T& a_newer) puts
	 * an older value that nobody took in front of the newer one, on the posting thread.
	 */
	template <auto a_join>
	struct Joined
	{};

	template <class T, class Rule>
	struct LatestSlot;

	/**
	 * @brief OMS's latest-wins mailbox (org::async::LatestSlot) with the rule for a value that was replaced before its consumer took
	 * it. The rule has no default: a consumer may skip values, so a slot whose values hold changes would lose them.
	 */
	template <class T>
	struct LatestSlot<T, WholeValue> : org::async::LatestSlot<T>
	{};

	/** @brief One thread posts at a time, or the joins would not follow the order the values were made in. */
	template <class T, auto a_join>
	struct LatestSlot<T, Joined<a_join>> : private org::async::LatestSlot<T>
	{
		using Base = org::async::LatestSlot<T>;
		using Base::Take;
		using Base::TakeInto;

		void Post(std::unique_ptr<T> a_value)
		{
			static_assert(std::is_invocable_v<decltype(a_join), const T&, T&>);
			// The consumer only empties the slot, so what this takes is all that is waiting.
			if (const auto older = Base::Take())
				a_join(std::as_const(*older), *a_value);
			Base::Post(std::move(a_value));
		}
	};
}
