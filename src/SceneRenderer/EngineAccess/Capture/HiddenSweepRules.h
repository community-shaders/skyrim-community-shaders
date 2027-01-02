#pragma once

// How the hidden sweep walks a tree in small steps, and how a read bit is compared with a record. No engine types: the CPU tests compile it.

#include <array>
#include <cstdint>

namespace SceneRenderer::HiddenSweep
{
	/**
	* @brief A depth first walk of a tree, a few child slots at a time, while the tree changes between the steps. It keeps no reference. Between
	* two steps it knows its place only by the slots of the open nodes and the addresses that were in them. The next step goes down from the
	* root again and compares each address with the child that is in the slot now, so an address from the last step is never followed.
	* Where a child differs, the walk goes on at that slot.
	*
	* Tree: Object, Slots(object), 0 for one without children, and Child(object, slot), which may be null.
	*/
	template <class Tree, std::uint32_t kDepth = 64>
	class TreeCursor
	{
	public:
		using Object = typename Tree::Object;
		struct Step
		{
			std::uint32_t slots = 0;  // the root and the child slots read, empty ones too
			bool ended = false;       // the whole tree was read. The next step starts again at the root
		};

		/** @brief Reads at most a_most slots and gives each object to a_visit. A root that isn't the last step's starts a new walk. Null: nothing is read, and the walk has ended. */
		template <class Visit>
		Step Walk(Object* a_root, std::uint32_t a_most, Visit&& a_visit)
		{
			Step out;
			if (!a_root) {
				root = nullptr;
				out.ended = true;
				return out;
			}
			if (!a_most)
				return out;
			if (root != a_root) {
				root = a_root;
				open = slot = 0;
				++out.slots;
				a_visit(*a_root);
			}
			// The objects of the open nodes, taken from the tree as it is now.
			std::array<Object*, kDepth + 1> live;
			live[0] = a_root;
			for (std::uint32_t at = 0; at < open; ++at) {
				Object* child = path[at].slot < Tree::Slots(*live[at]) ? Tree::Child(*live[at], path[at].slot) : nullptr;
				if (child != path[at].object) {
					slot = path[at].slot;
					open = at;
					break;
				}
				live[at + 1] = child;
			}
			while (out.slots < a_most) {
				Object& node = *live[open];
				if (slot >= Tree::Slots(node)) {
					if (!open) {
						root = nullptr;
						out.ended = true;
						return out;
					}
					slot = path[--open].slot + 1;
					continue;
				}
				Object* child = Tree::Child(node, slot);
				++out.slots;
				if (!child) {
					++slot;
					continue;
				}
				a_visit(*child);
				if (open < kDepth && Tree::Slots(*child)) {
					path[open] = { child, slot };
					live[++open] = child;
					slot = 0;
				} else
					++slot;
			}
			return out;
		}

	private:
		struct Open
		{
			const Object* object = nullptr;  // compared only
			std::uint32_t slot = 0;
		};
		std::array<Open, kDepth> path;
		const Object* root = nullptr;  // compared only. Null: the next step starts at the root
		std::uint32_t open = 0;        // the nodes open below the root
		std::uint32_t slot = 0;        // the next one to read, of the innermost open node
	};

	/** @brief Whether a batch's wrong bits are a mod's store to a whole part of the world, and not the few that one toggles all the time. */
	constexpr bool ManyDiffer(std::uint32_t a_differ, std::uint32_t a_count)
	{
		return a_differ >= 16 && a_differ * 8 >= a_count;
	}

	enum class Verdict : std::uint8_t
	{
		Unknown,  // no record: nothing here is drawn from it
		Same,
		Outranked,  // the record's bit was written, captured or read again after the read
		Differs
	};

	/** @brief A bit read after the number a_sequence was taken, against a_record, which may be null. */
	template <class Record>
	Verdict Judge(const Record* a_record, bool a_hidden, std::uint64_t a_sequence)
	{
		if (!a_record)
			return Verdict::Unknown;
		if (((a_record->flags & 1u) != 0) == a_hidden)
			return Verdict::Same;
		return a_sequence < a_record->sequence || a_sequence < a_record->hiddenSequence ? Verdict::Outranked : Verdict::Differs;
	}
}
