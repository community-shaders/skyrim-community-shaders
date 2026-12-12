#pragma once

#include <ankerl/unordered_dense.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace DCLF::ScenePublish
{
	using KeySet = ankerl::unordered_dense::set<const void*>;

	/**
	* @brief The members of one key of the scene index's maps, each listed once. Most keys have one to three members and a few, next to the
	* world's root, have every geometry: so the first ones are held in place and a hash set takes over from there.
	*
	* The order is part of the contract, as ankerl's set has it: a new member goes to the end, and an erase moves the last one into the gap.
	* A walk by index from the last member to the first, with edits between its steps, therefore sees every member that was there at its
	* start and stayed (SceneIndex::LeaveSlice). Moving from one form to the other keeps every index.
	*/
	class MemberSet
	{
	public:
		static constexpr std::size_t kInPlace = 4;

		[[nodiscard]] std::size_t size() const { return many ? many->size() : count; }
		[[nodiscard]] bool empty() const { return size() == 0; }
		[[nodiscard]] const void* const* begin() const { return many ? many->values().data() : few.data(); }
		[[nodiscard]] const void* const* end() const { return begin() + size(); }
		[[nodiscard]] const void* operator[](std::size_t a_at) const { return begin()[a_at]; }
		[[nodiscard]] bool contains(const void* a_member) const { return many ? many->contains(a_member) : Find(a_member) != count; }

		/** @brief False when it was listed already. */
		bool insert(const void* a_member)
		{
			if (!many) {
				if (Find(a_member) != count)
					return false;
				if (count < kInPlace) {
					few[count++] = a_member;
					return true;
				}
				many = std::make_unique<KeySet>(few.begin(), few.end());
			}
			return many->insert(a_member).second;
		}

		/** @brief False when it was not listed. */
		bool erase(const void* a_member)
		{
			if (many)
				return many->erase(a_member) != 0;
			const auto at = Find(a_member);
			if (at == count)
				return false;
			few[at] = few[--count];
			return true;
		}

	private:
		[[nodiscard]] std::uint32_t Find(const void* a_member) const
		{
			std::uint32_t at = 0;
			while (at < count && few[at] != a_member)
				++at;
			return at;
		}

		std::array<const void*, kInPlace> few{};  // the first `count`, while `many` is null
		std::unique_ptr<KeySet> many;
		std::uint32_t count = 0;
	};
}
