#pragma once

#include <ORGModuleServices/Async/PinnedVersions.h>

#include <ankerl/unordered_dense.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <ranges>
#include <span>
#include <utility>
#include <vector>

/**
* The scene's lights: which there are, the keys their writers move them under, and their newest values. No engine types, no engine reads and no locks.
*
* One owner keeps them. A hook finds the lights that it wrote in the newest index, a version that doesn't change, reads them and logs the reads. Each read takes the next of one
* order for all lights, after the engine's write and before it reads, so of two reads the one with the higher order has seen both writes, and it stays.
*
* A hook that came before the index with a light, or with the keys that the light has now, doesn't find it. So the owner reads what is new in an index itself, after it published that
* one: whoever wrote before finds the index too late, but is seen by that read. Whoever writes after finds the light.
*/
namespace SceneRenderer::ScenePublish
{
	/** @brief A hook's read of a light. With keys: those its writers publish it under, and after them the objects above it, come as bytes. */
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
	/** @brief A light was queued for the scene. The log holds a reference on it. */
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

	/**
	* @brief Types: Value, what is read of a light, comparable. Hold, a shared owner of a reference on a light, and Adopt(light), a Hold of the reference that a LightAdded came with.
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
		/** @brief What the hooks look in. */
		struct Index
		{
			std::vector<Light> lights;
			using Lists = ankerl::unordered_dense::map<const void*, std::vector<std::uint32_t>>;
			Lists keys;   // the lights whose writers publish this key. A light's own node is one
			Lists above;  // the lights under this object

			template <class Visit>
			void In(const Lists& a_lists, const void* a_key, Visit&& a_visit) const
			{
				if (const auto it = a_lists.find(a_key); it != a_lists.end())
					for (const auto at : it->second)
						a_visit(lights[at]);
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
				if (!(state.value == a_read.value)) {
					state.value = a_read.value;
					changed = true;
				}
			}
			if (!a_read.keyed || a_read.order <= state.keysOrder)
				return;
			const bool first = !std::exchange(state.keysOrder, a_read.order);
			const auto keys = a_keys.first(a_read.keys), above = a_keys.subspan(a_read.keys);
			if (!first && state.cell == a_read.cell && std::ranges::equal(state.keys, keys) && std::ranges::equal(state.above, above))
				return;
			state.cell = a_read.cell;
			state.keys.assign(keys.begin(), keys.end());
			state.above.assign(above.begin(), above.end());
			state.fresh = indexChanged = true;
		}

		/** @brief The lights that a_gone(light's hold) says nothing else needs any more go. */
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

		/**
		* @brief After the logs were taken: a new index when what it holds changed. Then a_read(light) for each light that is new in it or has other keys, which has to Take a read with
		* keys made after this call. a_floor: every removal numbered below it was taken, and every add that came before one.
		*/
		template <class ReadAgain>
		void Publish(std::uint64_t a_floor, ReadAgain&& a_read)
		{
			std::erase_if(removed, [&](const auto& a_one) { return a_one.second < a_floor; });
			retired.Collect([](std::unique_ptr<const Index>&&) {});
			if (!indexChanged)
				return;
			indexChanged = false;
			auto next = std::make_unique<Index>();
			std::vector<std::pair<const void*, const void*>> again;
			next->lights.reserve(states.size());
			for (auto& [light, state] : states) {
				const auto at = static_cast<std::uint32_t>(next->lights.size());
				next->lights.push_back({ light, state.node, state.cell, state.hold });
				for (const void* key : state.keys)
					next->keys[key].push_back(at);
				for (const void* node : state.above)
					next->above[node].push_back(at);
				if (std::exchange(state.fresh, false))
					again.emplace_back(light, state.node);
			}
			auto before = std::exchange(current, std::move(next));
			const auto epoch = index.Publish(current.get());
			if (before)
				retired.Add(epoch, std::move(before));
			for (const auto& [light, node] : again)
				a_read(light, node);
		}

		/** @brief Whether a light came or went or has another value since the last call. */
		bool TakeChanged() { return std::exchange(changed, false); }
		/** @brief a_light's newest value, null for one that isn't here. */
		const Value* Find(const void* a_light) const
		{
			const auto it = states.find(a_light);
			return it != states.end() && it->second.order ? &it->second.value : nullptr;
		}
		/**
		* @brief For a check: 0 when a_read's light has its value and can be found by all its keys, or isn't here. Else the order of the newest read it has. a_read was
		* made with keys, sorted ones, and not taken. A light that was detached with what is above it keeps the keys it had in the world.
		*/
		std::uint64_t Differs(const LightRead<Value>& a_read, std::span<const void* const> a_keys) const
		{
			const auto it = states.find(a_read.light);
			if (it == states.end())
				return 0;
			const auto& state = it->second;
			const bool same = state.value == a_read.value && state.cell == a_read.cell && std::ranges::includes(state.keys, a_keys.first(a_read.keys)) &&
			                  std::ranges::equal(state.above | std::views::take(a_keys.size() - a_read.keys), a_keys.subspan(a_read.keys));
			return same ? 0 : state.order;
		}
		/** @brief a_visit(light, node, value). */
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
			bool fresh = false;  // its keys aren't in the index that the hooks read
		};
		void Drop(const void* a_light)
		{
			if (states.erase(a_light))
				changed = indexChanged = true;
		}

		ankerl::unordered_dense::map<const void*, State> states;
		ankerl::unordered_dense::map<const void*, std::uint64_t> removed;  // the last removals: an add of another thread may come after one
		std::unique_ptr<const Index> current;
		org::async::PinnedVersion<Index, Points> index;
		org::async::Retired<std::unique_ptr<const Index>, Points> retired;
		bool changed = false, indexChanged = false;
	};
}
