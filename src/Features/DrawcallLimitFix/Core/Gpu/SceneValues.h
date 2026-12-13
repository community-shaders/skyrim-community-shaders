#pragma once

#include "Features/DrawcallLimitFix/Core/Gpu/SceneSteps.h"

#include <ankerl/unordered_dense.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <tuple>
#include <utility>
#include <vector>

// The scene's values as of one cut, for as long as a job keeps them, while the lane that owns them writes the next ones. No engine types.
namespace DCLF::ScenePublish
{
	/** @brief Values of several kinds by key, and what changed of them. */
	template <class... Kinds>
	struct KeyedValues
	{
		/** @brief Keys by kind, written or removed. */
		struct Changes
		{
			std::array<std::vector<const void*>, sizeof...(Kinds)> keys;
			bool Empty() const
			{
				return std::ranges::all_of(keys, [](const auto& a_keys) { return a_keys.empty(); });
			}
			std::size_t Size() const
			{
				std::size_t size = 0;
				for (const auto& of : keys)
					size += of.size();
				return size;
			}
		};

		template <class V>
		struct Held
		{
			V value;
			std::uint64_t listed = 0;  // the newest version that has it among its changes
		};
		std::tuple<ankerl::unordered_dense::map<const void*, Held<Kinds>>...> maps;

		/** @brief a_key's value, or null. */
		template <std::size_t Kind>
		const auto* Find(const void* a_key) const
		{
			const auto& map = std::get<Kind>(maps);
			const auto it = map.find(a_key);
			return it != map.end() ? &it->second.value : nullptr;
		}
		std::size_t Size() const
		{
			return std::apply([](const auto&... a_map) { return (a_map.size() + ...); }, maps);
		}
		/** @brief What a_changes names becomes a_from's. */
		void Copy(const Changes& a_changes, const KeyedValues& a_from) { Copy(a_changes, a_from, std::index_sequence_for<Kinds...>{}); }

	private:
		template <std::size_t... Kind>
		void Copy(const Changes& a_changes, const KeyedValues& a_from, std::index_sequence<Kind...>)
		{
			const auto one = [](const std::vector<const void*>& a_keys, auto& a_to, const auto& a_source) {
				for (const void* key : a_keys)
					if (const auto it = a_source.find(key); it != a_source.end())
						a_to.insert_or_assign(key, it->second);
					else
						a_to.erase(key);
			};
			(one(a_changes.keys[Kind], std::get<Kind>(maps), std::get<Kind>(a_from.maps)), ...);
		}
	};

	/**
	* @brief A few copies of Values (KeyedValues), so that one owner writes while any thread reads, and neither waits. The owner writes in a
	* copy that nobody else has. Sealing it gives it to readers, who can keep it as long as they like. A copy that its last reader let go of
	* is written again once what changed meanwhile is copied to it from the newest.
	*/
	template <class Values, class Points = NoStops>
	class ValueCopies
	{
	public:
		using Changes = typename Values::Changes;
		using Sealed = std::shared_ptr<const Values>;

		ValueCopies() = default;
		ValueCopies(const ValueCopies&) = delete;
		ValueCopies& operator=(const ValueCopies&) = delete;

		/** @brief What was sealed, and what the owner wrote in it: each key once, or more often if it was removed. */
		struct Version
		{
			Sealed values;
			std::shared_ptr<const Changes> changes;
		};

		/** @brief The owner: a value for the next version. */
		template <std::size_t Kind, class V>
		void Write(const void* a_key, V&& a_value)
		{
			auto& held = std::get<Kind>(Next().maps)[a_key];
			held.value = std::forward<V>(a_value);
			if (std::exchange(held.listed, number + 1) != number + 1)
				changes.keys[Kind].push_back(a_key);
		}
		/** @brief The owner: the next version has no value for a_key. */
		template <std::size_t Kind>
		void Remove(const void* a_key)
		{
			if (std::get<Kind>(Next().maps).erase(a_key))
				changes.keys[Kind].push_back(a_key);
		}
		/** @brief The owner: the next version as it is now. */
		const Values& Written() { return Next(); }
		/** @brief The owner: whether it wrote since the last version. */
		bool Changed() const { return !changes.Empty(); }
		/** @brief The owner: what it wrote becomes the newest version, one number higher. */
		Version Seal()
		{
			(void)Next();
			auto* const copy = std::exchange(writing, nullptr);
			copy->number = ++number;
			copy->read.store(true, std::memory_order_relaxed);
			history.push_back(std::make_shared<const Changes>(std::exchange(changes, {})));
			if (history.size() > kMostBehind)
				history.pop_front();
			newest = Sealed(&copy->values, [copy](const Values*) {
				Points::At();
				// Release: pairs with Free's acquire, so the owner writes after the last read.
				copy->read.store(false, std::memory_order_release);
			});
			return { newest, history.back() };
		}
		std::uint64_t Number() const { return number; }
		std::size_t Copies() const { return copies.size(); }
		/** @brief How often a copy was made whole, and how many values were copied in all. */
		std::uint64_t wholes = 0, copied = 0;

	private:
		struct Copy
		{
			Values values;
			std::uint64_t number = 0;
			std::atomic<bool> read{ false };  // a reader may have it
		};
		// A copy further behind than this is made whole: the changes it lacks aren't known any more.
		static constexpr std::size_t kMostBehind = 64;

		/** @brief The copy to write in. */
		Values& Next()
		{
			if (!writing)
				writing = Free();
			return writing->values;
		}
		/** @brief A copy that nobody reads, with the newest values. */
		Copy* Free()
		{
			// One that fell too far behind would be copied whole, so it goes: readers that held many at once leave no more than a few. Acquire:
			// see Seal.
			std::erase_if(copies, [&](const auto& a_copy) { return number - a_copy->number > kMostBehind && !a_copy->read.load(std::memory_order_acquire); });
			Copy* next = nullptr;
			// The one with the least to copy.
			for (const auto& copy : copies)
				// Acquire: see Seal. The newest is never free, because the owner has it too.
				if (!copy->read.load(std::memory_order_acquire) && (!next || copy->number > next->number))
					next = copy.get();
			Points::At();
			if (!next)
				next = copies.emplace_back(std::make_unique<Copy>()).get();
			if (!newest)
				return next;
			const auto behind = number - next->number;
			std::size_t behindBy = 0;
			if (behind <= history.size())
				for (auto at = history.size() - behind; at < history.size(); ++at)
					behindBy += history[at]->Size();
			if (behind > history.size() || behindBy > newest->Size()) {
				next->values = *newest;
				++wholes;
				copied += newest->Size();
			} else {
				for (auto at = history.size() - behind; at < history.size(); ++at)
					next->values.Copy(*history[at], *newest);
				copied += behindBy;
			}
			next->number = number;
			return next;
		}

		std::vector<std::unique_ptr<Copy>> copies;
		std::deque<std::shared_ptr<const Changes>> history;  // of the last versions
		Changes changes;                                     // of the next one
		Copy* writing = nullptr;
		Sealed newest;  // before the copies go
		std::uint64_t number = 0;
	};

	/**
	* @brief What changed for a reader that saw the version numbered a_seen last and now has a_number, whose a_changes are since the one before
	* it: a_change(a_changes), or a_all() when it missed one. Nothing when it saw this one.
	*/
	template <class Changes, class Change, class All>
	void SinceSeen(std::uint64_t a_number, std::uint64_t& a_seen, const Changes& a_changes, Change&& a_change, All&& a_all)
	{
		const auto seen = std::exchange(a_seen, a_number);
		if (seen == a_number)
			return;
		if (seen + 1 == a_number)
			a_change(a_changes);
		else
			a_all();
	}

	/**
	* @brief The write a row was last sampled from. A row that finds the same write again has come to rest: the engine's next update copied its
	* world to its previous world. Each row has its own, because two rows, or two jobs with one version, may read one write.
	*/
	struct SampledWrite
	{
		std::uint64_t write = 0;
		bool Rests(std::uint64_t a_write) { return std::exchange(write, a_write) == a_write; }
	};
}
