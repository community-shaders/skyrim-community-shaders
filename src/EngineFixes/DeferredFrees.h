#pragma once

#include <ORGModuleServices/Async/PinnedVersions.h>
#include <Render/Runtime/PushStack.h>

#include <cstdint>
#include <memory>

// When a block that background readers may still hold can be freed. Free of engine types, so a CPU test covers it
// (tests/DrawcallLimitFixCPU/DeferredFreesTests.cpp). No thread waits for another here.
namespace EngineFixes
{
	/**
	 * @brief The blocks that wait for the runs that may hold them, a lock-free stack. A run holds an org::async::BasicReaderEpochs<Runs>::Pin;
	 * Runs is a type of this owner's own, so its runs delay no other retirement. Entry has `Entry* next` and `std::uint64_t freeAt`, the
	 * epoch that Advance returned after the block was unlinked.
	 *
	 * Only the dropping threads touch the stack. Whole chains are pushed and the whole stack is taken, never one entry, so a head freed and
	 * allocated again in between does no harm (no ABA). What is left at process end stays: nothing may free engine blocks then.
	 */
	template <class Entry, class Runs>
	class DeferredFrees
	{
	public:
		using Epochs = org::async::BasicReaderEpochs<Runs>;

		/** @brief The release publishes the entry, and the drop it stands for, to the thread that takes it. */
		void Push(std::unique_ptr<Entry> a_entry)
		{
			auto* entry = a_entry.release();
			pending.PushChain(entry, entry);
		}

		/**
		 * @brief Takes the whole stack, calls a_free(Entry&) for the entries no running reader can still hold, and pushes the rest back.
		 * A drain that runs meanwhile does not see them and leaves them to the next one.
		 *
		 * Why a free is safe: when a run found the block, its pin was stored before that read, the read before the unlink was visible, and
		 * the unlink before Advance's increment and the push. Taking the stack (acquire, against the push's release) puts Oldest's loads after
		 * all of them, so the stack is taken first. They see the run's epoch, which is below freeAt and keeps the entry, or what the reader
		 * stored later, after its last read, and the load acquires that. The pin's store and the increment are locked instructions, which keep
		 * the engine's plain accesses around them on their side on x86.
		 */
		template <class Free>
		void Drain(Free&& a_free)
		{
			auto* entry = pending.TakeAll();
			if (!entry)
				return;
			const auto oldest = Epochs::Oldest();
			Entry *first = nullptr, *last = nullptr;
			while (entry) {
				auto* next = entry->next;
				if (entry->freeAt > oldest) {
					entry->next = first;
					first = entry;
					if (!last)
						last = entry;
				} else {
					a_free(*entry);
					delete entry;
				}
				entry = next;
			}
			if (first)
				pending.PushChain(first, last);
		}

	private:
		org::runtime::IntrusiveStack<Entry, &Entry::next, org::runtime::QueueTeardown::Leak> pending;
	};
}
