#pragma once

#include <ORGModuleServices/Async/PinnedVersions.h>

#include <ankerl/unordered_dense.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <ranges>
#include <span>
#include <utility>
#include <vector>

/**
 * The scene's lights, the keys their writers move them under, and their newest values. No engine types and no locks.
 *
 * One owner keeps them. A hook finds the lights it wrote in the newest index, an immutable version, reads them and logs the reads. Each read
 * takes the next of one order after the engine's write and before it reads, so of two reads the one with the higher order has seen
 * both writes, and it stays.
 *
 * A hook that ran before the index had a light, or its present keys, doesn't find it. So after publishing an index the owner reads what is
 * new in it (ReadFresh). Those reads follow the light's parents, so they wait until nothing else changes the graph.
 *
 * A writer that no hook sees leaves an old value. Whoever comes by such a light calls Doubt, and the owner reads it while no writer runs
 * (ReadDoubted), for as long as each read finds another value.
 */
namespace SceneRenderer::ScenePublish
{
	/** @brief With keyed, the keys its writers publish it under and then the objects above it come as bytes. */
	template <class Value>
	struct LightRead
	{
		const void* light = nullptr;
		std::uint64_t order = 0;
		Value value;
		const void* cell = nullptr;
		std::uint32_t keys = 0;
		bool keyed = false;
	};
	/** @brief A read of a_light now: a_read(read) fills in the values and, with a_keyed, the cell and the count of keys. */
	template <class Value, class Read>
	LightRead<Value> ReadLightInOrder(std::atomic<std::uint64_t>& a_orders, const void* a_light, bool a_keyed, Read&& a_read)
	{
		LightRead<Value> read{ a_light, a_orders.fetch_add(1, std::memory_order_seq_cst) + 1 };
		read.keyed = a_keyed;
		a_read(read);
		return read;
	}
	/** @brief The log holds a reference on the light. */
	struct LightAdded
	{
		const void* light = nullptr;
		const void* node = nullptr;  // its object in the graph
		std::uint64_t number = 0;
	};
	struct LightRemoved
	{
		const void* light = nullptr;
		std::uint64_t number = 0;
	};

	/** @brief What the hooks logged, by kind. */
	template <class Value>
	struct LightLogs
	{
		struct Read
		{
			LightRead<Value> read;
			std::size_t keys;
			std::size_t count;
		};
		std::vector<LightAdded> added;
		std::vector<LightRemoved> removed;
		std::vector<Read> reads;
		std::vector<const void*> keys;

		void Clear() { added.clear(), removed.clear(), reads.clear(), keys.clear(); }
		void Add(const LightAdded& a_added, std::span<const std::byte>) { added.push_back(a_added); }
		void Add(const LightRemoved& a_removed, std::span<const std::byte>) { removed.push_back(a_removed); }
		void Add(const LightRead<Value>& a_read, std::span<const std::byte> a_bytes)
		{
			const auto at = keys.size();
			keys.resize(at + a_bytes.size() / sizeof(void*));
			std::memcpy(keys.data() + at, a_bytes.data(), a_bytes.size());
			reads.push_back({ a_read, at, keys.size() - at });
		}
	};

	/**
	 * @brief Types has Value, comparable, Hold, a shared owner of a reference on a light, Adopt(light), a Hold of a LightAdded's reference, and
	 * KeepAbove(value, from), which copies what depends on the objects above the light. Only a keyed read has that part right.
	 * Everything but Read is the owner's.
	 */
	template <class Types, class Points = org::async::NoPinStops>
	class SceneLights
	{
	public:
		using Value = typename Types::Value;
		using Hold = typename Types::Hold;
		struct Light
		{
			const void* light = nullptr;
			const void* node = nullptr;
			const void* cell = nullptr;
			Hold hold;
		};
		struct Index
		{
			std::vector<Light> lights;
			using Lists = ankerl::unordered_dense::map<const void*, std::vector<std::uint32_t>>;
			Lists keys;   // the lights whose writers publish this key, a light's own node included
			Lists above;  // the lights under this object, or whose own node it is

			template <class Visit>
			void In(const Lists& a_lists, const void* a_key, Visit&& a_visit) const
			{
				if (const auto it = a_lists.find(a_key); it != a_lists.end())
					for (const auto at : it->second)
						a_visit(lights[at]);
			}
			/** @brief For the hook of a move that names a_key: a_read(light, keyed) for each light that it moved. */
			template <class Read>
			void Moved(const void* a_key, Read&& a_read) const
			{
				In(keys, a_key, [&](const Light& a_light) { a_read(a_light, false); });
			}
			/** @brief For the hook of a_node's attach: a_read(light, keyed) for each light under it or with it as its node, which may have other keys now. */
			template <class Read>
			void Attached(const void* a_node, Read&& a_read) const
			{
				In(above, a_node, [&](const Light& a_light) { a_read(a_light, true); });
			}
		};

		typename org::async::PinnedVersion<Index, Points>::Reader Read() const { return index.Read(); }

		void Take(const LightAdded& a_added)
		{
			auto hold = Types::Adopt(a_added.light);
			if (const auto it = removed.find(a_added.light); it != removed.end() && it->second > a_added.number)
				return;
			auto [it, added] = states.try_emplace(a_added.light);
			it->second.added = (std::max)(it->second.added, a_added.number);
			if (!added)
				return;
			it->second.hold = std::move(hold);
			it->second.node = a_added.node;
			it->second.fresh = changed = indexChanged = true;
		}
		void Take(const LightRemoved& a_removed)
		{
			auto& number = removed[a_removed.light];
			number = (std::max)(number, a_removed.number);
			if (const auto it = states.find(a_removed.light); it != states.end() && it->second.added < a_removed.number)
				Drop(a_removed.light);
		}
		void Take(const LightRead<Value>& a_read, std::span<const void* const> a_keys)
		{
			const auto it = states.find(a_read.light);
			if (it == states.end())
				return;
			auto& state = it->second;
			if (a_read.order > state.order) {
				state.order = a_read.order;
				auto value = a_read.value;
				if (!a_read.keyed)
					Types::KeepAbove(value, state.value);
				SetValue(state, value);
			}
			if (!a_read.keyed || a_read.order <= state.keysOrder)
				return;
			const bool first = !std::exchange(state.keysOrder, a_read.order);
			if (a_read.order < state.order) {
				auto value = state.value;
				Types::KeepAbove(value, a_read.value);
				SetValue(state, value);
			}
			const auto keys = a_keys.first(a_read.keys), above = a_keys.subspan(a_read.keys);
			if (!first && state.cell == a_read.cell && std::ranges::equal(state.keys, keys) && std::ranges::equal(state.above, above))
				return;
			state.cell = a_read.cell;
			state.keys.assign(keys.begin(), keys.end());
			state.above.assign(above.begin(), above.end());
			state.fresh = indexChanged = true;
		}

		/**
		 * @brief Takes what the hooks logged and publishes the index. a_logs is the owner's memory for it.
		 * @param a_seal nothing else changes the graph until this returns, so the lights new in an index are read (ReadFresh with a_read).
		 * @param a_floor() every add and removal numbered below it was logged before the call.
		 * @param a_fill(a_logs) adds what was logged before the call.
		 * @param a_taken(a_logs) runs once the scene has them.
		 */
		template <class Floor, class Fill, class Taken, class ReadAgain>
		void TakeLogs(LightLogs<Value>& a_logs, bool a_seal, Floor&& a_floor, Fill&& a_fill, Taken&& a_taken, ReadAgain&& a_read)
		{
			const std::uint64_t floor = a_floor();
			a_logs.Clear();
			a_fill(a_logs);
			// Logs of different threads come in any order: a light is there before a read of it is taken.
			for (const auto& one : a_logs.added)
				Take(one);
			for (const auto& one : a_logs.removed)
				Take(one);
			for (const auto& one : a_logs.reads)
				Take(one.read, std::span(a_logs.keys).subspan(one.keys, one.count));
			a_taken(std::as_const(a_logs));
			Publish(floor);
			if (a_seal)
				ReadFresh(a_read);
		}

		/** @brief Drops the lights whose hold a_gone says nothing else needs. */
		template <class Gone>
		std::size_t Sweep(Gone&& a_gone)
		{
			std::vector<const void*> gone;
			for (const auto& [light, state] : states)
				if (a_gone(state.hold))
					gone.push_back(light);
			for (const void* light : gone)
				Drop(light);
			return gone.size();
		}

		/** @brief After the logs were taken. a_floor: every removal numbered below it was taken, and every add that came before one. */
		void Publish(std::uint64_t a_floor)
		{
			std::erase_if(removed, [&](const auto& a_one) { return a_one.second < a_floor; });
			retired.Collect([](std::unique_ptr<const Index>&&) {});
			if (!indexChanged)
				return;
			indexChanged = false;
			auto next = std::make_unique<Index>();
			next->lights.reserve(states.size());
			for (auto& [light, state] : states) {
				const auto at = static_cast<std::uint32_t>(next->lights.size());
				next->lights.push_back({ light, state.node, state.cell, state.hold });
				for (const void* key : state.keys)
					next->keys[key].push_back(at);
				next->above[state.node].push_back(at);
				for (const void* node : state.above)
					next->above[node].push_back(at);
				if (std::exchange(state.fresh, false))
					state.owed = anyOwed = true;
			}
			auto before = std::exchange(current, std::move(next));
			const auto epoch = index.Publish(current.get());
			if (before)
				retired.Add(epoch, std::move(before));
		}
		/** @brief After Publish, while nothing else changes the graph: a_read(light) for each light new in an index. It must Take a keyed read made now. */
		template <class ReadAgain>
		void ReadFresh(ReadAgain&& a_read)
		{
			if (!std::exchange(anyOwed, false))
				return;
			std::vector<const void*> again;
			for (auto& [light, state] : states)
				if (std::exchange(state.owed, false))
					again.push_back(light);
			for (const void* light : again)
				a_read(light);
		}

		/** @brief a_light may have changed without a hook. */
		void Doubt(const void* a_light)
		{
			if (const auto it = states.find(a_light); it != states.end() && !std::exchange(it->second.doubted, true))
				doubted.push_back(a_light);
		}
		/** @brief While no writer runs: a_read(light) must Take a read made now. A light whose value changed stays doubted. Returns the number of reads. */
		template <class ReadAgain>
		std::size_t ReadDoubted(ReadAgain&& a_read)
		{
			std::size_t reads = 0;
			std::erase_if(doubted, [&](const void* a_light) {
				const auto it = states.find(a_light);
				if (it == states.end())
					return true;
				auto& state = it->second;
				const auto before = state.value;
				++reads;
				a_read(a_light);
				state.doubted = state.value != before;
				return !state.doubted;
			});
			return reads;
		}

		/** @brief Whether a light came, went or changed since the last call. */
		bool TakeChanged() { return std::exchange(changed, false); }
		/** @brief Null when it isn't here. */
		const Value* Find(const void* a_light) const
		{
			const auto it = states.find(a_light);
			return it != states.end() && it->second.order ? &it->second.value : nullptr;
		}
		/**
		 * @brief For a check with a keyed read of sorted keys: 0 when the light has its value and can be found by all its keys, or isn't here. Else
		 * the order of its newest read. A detached light may keep more keys than it has, since the engine may drop it later without a call.
		 */
		std::uint64_t Differs(const LightRead<Value>& a_read, std::span<const void* const> a_keys) const
		{
			const auto it = states.find(a_read.light);
			if (it == states.end())
				return 0;
			const auto& state = it->second;
			return state.value == a_read.value && !*Unfound(a_read, a_keys) ? 0 : state.order;
		}
		/** @brief For a check: which of a_read's places lacks the light. Empty for none. */
		const char* Unfound(const LightRead<Value>& a_read, std::span<const void* const> a_keys) const
		{
			const auto it = states.find(a_read.light);
			if (it == states.end())
				return "";
			const auto& state = it->second;
			return a_read.cell && state.cell != a_read.cell                                                                      ? "cell" :
			       !std::ranges::includes(state.keys, a_keys.first(a_read.keys))                                                 ? "keys" :
			       !std::ranges::equal(state.above | std::views::take(a_keys.size() - a_read.keys), a_keys.subspan(a_read.keys)) ? "objects above it" :
			                                                                                                                       "";
		}
		template <class Visit>
		void ForEach(Visit&& a_visit) const
		{
			for (const auto& [light, state] : states)
				if (state.order)
					a_visit(light, state.node, state.value);
		}
		std::size_t Size() const { return states.size(); }

	private:
		struct State
		{
			Hold hold{};
			const void* node = nullptr;
			const void* cell = nullptr;
			Value value{};
			std::uint64_t added = 0, order = 0, keysOrder = 0;
			std::vector<const void*> keys, above;
			bool fresh = false;  // its keys aren't in the index yet
			bool owed = false;   // they are, but the owner hasn't read it since
			bool doubted = false;
		};
		void SetValue(State& a_state, const Value& a_value)
		{
			if (a_state.value == a_value)
				return;
			a_state.value = a_value;
			changed = true;
		}
		void Drop(const void* a_light)
		{
			if (states.erase(a_light))
				changed = indexChanged = true;
		}

		ankerl::unordered_dense::map<const void*, State> states;
		ankerl::unordered_dense::map<const void*, std::uint64_t> removed;  // the last removals, since another thread's add may come after one
		std::unique_ptr<const Index> current;
		org::async::PinnedVersion<Index, Points> index;
		org::async::Retired<std::unique_ptr<const Index>, Points> retired;
		std::vector<const void*> doubted;  // may name a light that left
		bool changed = false, indexChanged = false, anyOwed = false;
	};
}
