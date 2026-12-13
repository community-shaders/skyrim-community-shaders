#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace DCLF::ScenePublish
{
	/** @brief What a check of the scene index found (SceneIndex::Check, SceneIndex::Compare): differences by kind, and the first few of each. */
	class IndexReport
	{
	public:
		static constexpr std::size_t kExamples = 5;
		struct Kind
		{
			std::string name;
			std::uint64_t count = 0;
			std::vector<std::string> examples;
		};
		std::vector<Kind> kinds;
		std::uint64_t checked = 0;
		std::uint64_t early = 0;  // geometries attached before the index heard of any edit, which only the scene tree has (CompareTree)

		std::uint64_t Differences() const
		{
			std::uint64_t sum = 0;
			for (const auto& kind : kinds)
				sum += kind.count;
			return sum;
		}

		void Add(std::string_view a_kind, const void* a_key, const std::string& a_what = {})
		{
			auto it = std::ranges::find(kinds, a_kind, &Kind::name);
			if (it == kinds.end())
				it = kinds.insert(kinds.end(), Kind{ std::string(a_kind), 0, {} });
			if (++it->count > kExamples)
				return;
			char key[32];
			std::snprintf(key, sizeof(key), "%p", a_key);
			it->examples.push_back(std::string(key) + (a_what.empty() ? "" : " " + a_what));
		}

		/** @brief a_both(key, a, b) for the keys both maps hold. The others are differences. */
		template <class Map, class Pair>
		void Both(const std::string& a_kind, const Map& a_a, const Map& a_b, Pair&& a_both)
		{
			checked += a_a.size();
			for (const auto& [key, value] : a_a)
				if (const auto it = a_b.find(key); it != a_b.end())
					a_both(key, value, it->second);
				else
					Add(a_kind + " only in the first", key);
			for (const auto& [key, value] : a_b)
				if (!a_a.contains(key))
					Add(a_kind + " only in the second", key);
		}

		/** @brief Two maps from a key to its members, in any order. A member listed twice differs. */
		template <class Map>
		void Members(const std::string& a_kind, const Map& a_a, const Map& a_b)
		{
			const auto members = [](const auto& a_members) {
				std::vector<const void*> out(a_members.begin(), a_members.end());
				std::ranges::sort(out);
				return out;
			};
			for (const auto& [key, value] : a_a) {
				const auto it = a_b.find(key);
				if (it == a_b.end())
					Add(a_kind, key, std::to_string(value.size()) + " against none");
				else if (members(value) != members(it->second))
					Add(a_kind, key, std::to_string(value.size()) + " against " + std::to_string(it->second.size()));
			}
			for (const auto& [key, value] : a_b)
				if (!a_a.contains(key))
					Add(a_kind, key, "none against " + std::to_string(value.size()));
		}
	};
}
