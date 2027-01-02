#pragma once

// The game half's texcoord values, kept between reads: only what was written since is read again. No engine types: the CPU tests compile it.

#include <ankerl/unordered_dense.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace DCLF::Features::TextureTransforms
{
	/** @brief The slots of each material whose texcoords are read. */
	template <class Material>
	struct SlotIndex
	{
		static constexpr std::uint32_t kEnd = ~0u;
		ankerl::unordered_dense::map<const Material*, std::uint32_t> first;
		std::vector<std::uint32_t> next;  // of the same material, or kEnd

		template <class Slot>
		void Build(const std::vector<Slot>& a_slots)
		{
			first.clear();
			next.assign(a_slots.size(), kEnd);
			first.reserve(a_slots.size());
			for (std::uint32_t s = 0; s < a_slots.size(); ++s) {
				if (!a_slots[s].Texcoord())
					continue;
				const auto [it, added] = first.try_emplace(a_slots[s].material, s);
				if (!added) {
					next[s] = next[it->second];
					next[it->second] = s;
				}
			}
		}
	};

	/**
	 * @brief Keeps the values of the last read, and reads the texcoords, the first value of a slot's row. Records is
	 * SceneRenderer::TexcoordRecords, or what stands for it. A material is read again after a write, until both its buffers hold one value
	 * that the reader's flip count sees.
	 */
	template <class List, class Material>
	class TexcoordFollower
	{
	public:
		using Rows = decltype(List::first);

		/** @brief The kept values may then be old, even at the same flip count. */
		template <class Records>
		bool Written(const Records& a_records) const
		{
			return a_records.Writes() != writes;
		}

		/**
		 * @brief The list's rows into a_out, with the texcoords that a read of all of them would find. The other values are the last read's.
		 * @param a_last The list of the last call, or null, and a_rows what that call left in its a_out.
		 * @return The materials read, or kMissing when a_list names one without a record: missing.
		 */
		template <class Records>
		std::size_t Read(const List& a_list, const List* a_last, const Rows& a_rows, Rows& a_out, Records& a_records, std::uint32_t a_buffer,
			std::uint64_t a_flips)
		{
			constexpr auto kSelf = Records::Follower::MainRows;
			// Before the notes are taken, so a write in between is at worst read twice.
			writes = a_records.Writes();
			a_records.TakeWritten(kSelf, [&](const void* a_material) { again.insert(static_cast<const Material*>(a_material)); });
			if (&a_list == a_last)
				a_out = a_rows;
			else
				Carry(a_list, a_last, a_rows, a_out);
			rested.clear();
			for (const auto* material : again) {
				const auto it = a_list.index.first.find(material);
				if (it == a_list.index.first.end()) {
					a_records.Forget(kSelf, material);
					rested.push_back(material);
					continue;
				}
				typename Records::Value value{};
				const auto read = a_records.Follow(kSelf, material, a_buffer, a_flips, value);
				using Found = decltype(read);
				if (read == Found::NotHeld) {
					missing = material;
					return kMissing;
				}
				for (std::uint32_t s = it->second; s != a_list.index.kEnd; s = a_list.index.next[s])
					a_out[s][0] = value;
				if (read == Found::AtRest)
					rested.push_back(material);
			}
			const std::size_t count = again.size();
			for (const auto* material : rested)
				again.erase(material);
			return count;
		}

		static constexpr std::size_t kMissing = ~std::size_t{ 0 };
		const Material* missing = nullptr;

	private:
		/** @brief A slot that holds another material than in the last list starts from the list's own row, and its material is read. */
		void Carry(const List& a_list, const List* a_last, const Rows& a_rows, Rows& a_out)
		{
			a_out = a_list.first;
			for (std::size_t s = 0; s < a_out.size(); ++s) {
				const auto& slot = a_list.slots[s];
				if (a_last && s < a_last->slots.size() && a_last->slots[s] == slot)
					a_out[s] = a_rows[s];
				else if (slot.Texcoord())
					again.insert(slot.material);
			}
		}

		std::uint64_t writes = 0;  // when the last Read began
		// To read at the next call: written since, or not at rest at the last read.
		ankerl::unordered_dense::set<const Material*> again;
		std::vector<const Material*> rested;
	};
}
