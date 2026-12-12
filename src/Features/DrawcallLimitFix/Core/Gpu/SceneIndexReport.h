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
		std::uint64_t early = 0;       // geometries attached before the index heard of any edit, which only the scene tree has (CompareTree)
		std::uint64_t leftOwners = 0;  // structures out of the world whose references the engine cleared after they left (SceneIndex::Compare)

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

		/**
		* @brief Two maps from a key to its members, in any order. A member listed twice differs. Lights (the low bit set) and the members
		* a_skip names are left out.
		*/
		template <class Map, class Skip>
		void Members(const std::string& a_kind, const Map& a_a, const Map& a_b, Skip&& a_skip)
		{
			const auto members = [&](const auto& a_members) {
				std::vector<const void*> out;
				for (const void* member : a_members)
					if (!(reinterpret_cast<std::uintptr_t>(member) & 1) && !a_skip(member))
						out.push_back(member);
				std::ranges::sort(out);
				return out;
			};
			for (const auto& [key, value] : a_a) {
				const auto mine = members(value);
				const auto it = a_b.find(key);
				const auto others = it != a_b.end() ? members(it->second) : std::vector<const void*>{};
				if (mine != others)
					Add(a_kind, key, std::to_string(mine.size()) + " against " + std::to_string(others.size()));
			}
			for (const auto& [key, value] : a_b)
				if (!a_a.contains(key) && !members(value).empty())
					Add(a_kind, key, "none against " + std::to_string(value.size()));
		}

		template <class Map>
		void Members(const std::string& a_kind, const Map& a_a, const Map& a_b)
		{
			Members(a_kind, a_a, a_b, [](const void*) { return false; });
		}

		/** @brief Two copies of the records: their keys, world marks, user counts and kept versions. */
		template <class Map>
		void Marks(const std::string& a_kind, const Map& a_a, const Map& a_b)
		{
			Both(a_kind, a_a, a_b, [&](const void* a_key, const auto& a_one, const auto& a_two) {
				if (a_one.world != a_two.world)
					Add(a_kind + ": world", a_key);
				if (a_one.users != a_two.users)
					Add(a_kind + ": users", a_key, std::to_string(a_one.users) + " against " + std::to_string(a_two.users));
				if (a_one.kept != a_two.kept)
					Add(a_kind + ": kept", a_key, std::to_string(a_one.kept) + " against " + std::to_string(a_two.kept));
			});
		}

		/** @brief a_departed against a_map: it should name exactly the entries that are not the world's. */
		template <class Map, class Set>
		void Departed(const std::string& a_kind, const Map& a_map, const Set& a_departed)
		{
			for (const auto& [key, value] : a_map)
				if (value.world == a_departed.contains(key))
					Add(a_kind, key, value.world ? "the world's, listed" : "not the world's, not listed");
			for (const void* key : a_departed)
				if (!a_map.contains(key))
					Add(a_kind, key, "listed, gone");
		}

		/** @brief The records' user counts against a_users, counted from the geometries. */
		template <class Map, class Users>
		void Users(const std::string& a_kind, const Map& a_records, const Users& a_users)
		{
			checked += a_records.size();
			for (const auto& [key, record] : a_records) {
				const auto it = a_users.find(key);
				const std::uint32_t users = it != a_users.end() ? it->second : 0;
				if (record.users != users)
					Add(a_kind, key, std::to_string(record.users) + " counted, " + std::to_string(users) + " found");
			}
			for (const auto& [key, users] : a_users)
				if (!a_records.contains(key))
					Add(a_kind, key, "no record, " + std::to_string(users) + " found");
		}
	};
}
