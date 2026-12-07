#include "SkinPartitionWatch.h"

#include "Features/DrawcallLimitFix/Core/Engine/HookSites.h"

#include <atomic>
#include <mutex>

namespace DCLF::SkinPartitionWatch
{
	namespace
	{
		struct Watched
		{
			const void* copy;
			// The partitions a plan may still hold for this copy's skin: the copy's source, and that source's own sources while it was
			// a watched copy too.
			std::vector<const void*> sources;
		};
		std::mutex mutex;
		std::vector<Watched> watched;
		std::atomic<std::uint32_t> watchedCount{ 0 };
		std::atomic<std::uint64_t> copies{ 0 };
		std::atomic<std::uint64_t> endedCaptured{ 0 };
		std::atomic<std::uint64_t> endedFreed{ 0 };

		void Publish() { watchedCount.store(static_cast<std::uint32_t>(watched.size()), std::memory_order_relaxed); }

		/** @brief Ends the watch on a_copy, if any. Under the lock. */
		bool EndLocked(const void* a_copy)
		{
			const auto erased = std::erase_if(watched, [&](const Watched& a_entry) { return a_entry.copy == a_copy; });
			if (erased)
				Publish();
			return erased != 0;
		}

		void Note(const void* a_source, const void* a_copy)
		{
			std::lock_guard lock(mutex);
			copies.fetch_add(1, std::memory_order_relaxed);
			Watched entry{ a_copy, { a_source } };
			for (const auto& other : watched)
				if (other.copy == a_source)
					entry.sources.insert(entry.sources.end(), other.sources.begin(), other.sources.end());
			// A new object at a freed copy's address: its watch ended with the free, so none is replaced here.
			EndLocked(a_copy);
			watched.push_back(std::move(entry));
			Publish();
		}

		struct CreateDeepCopy
		{
			// The source is the partition a plan holds. The copy, in a_out, is the caller's and is stored later.
			static void thunk(RE::NiObject* a_this, RE::NiPointer<RE::NiObject>& a_out)
			{
				func(a_this, a_out);
				static const REL::Relocation<const RE::NiRTTI*> partitionRtti{ RE::NiSkinPartition::Ni_RTTI };
				if (a_this && a_out && a_this->GetRTTI() == partitionRtti.get())
					Note(a_this, a_out.get());
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct Destroy
		{
			// The scalar deleting destructor. A watched copy freed before any capture recorded it was never stored, or was replaced.
			static void* thunk(RE::NiSkinPartition* a_this, std::uint32_t a_flags)
			{
				if (Any()) {
					std::lock_guard lock(mutex);
					if (EndLocked(a_this))
						endedFreed.fetch_add(1, std::memory_order_relaxed);
				}
				return func(a_this, a_flags);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	void Install()
	{
		// It chains, so no entry check.
		stl::detour_thunk<CreateDeepCopy>(REL::RelocationID(68839, 70191));
		HookSites::NoteDetour("NiObject::CreateDeepCopy (RaceMenu's skin partition copies)", CreateDeepCopy::func.address());
		stl::write_vfunc<0x0, Destroy>(RE::VTABLE_NiSkinPartition[0]);
		if (CreateDeepCopy::func.address())
			logger::info("[DCLF] skin partition copies watched (NiObject::CreateDeepCopy, ~NiSkinPartition): RaceMenu's morphs of still actors are drawn too");
	}

	bool Any() { return watchedCount.load(std::memory_order_relaxed) != 0; }

	void Collect(std::vector<const void*>& a_out)
	{
		a_out.clear();
		std::lock_guard lock(mutex);
		for (const auto& entry : watched)
			a_out.insert(a_out.end(), entry.sources.begin(), entry.sources.end());
	}

	void Captured(const void* a_partition)
	{
		if (!a_partition || !Any())
			return;
		std::lock_guard lock(mutex);
		if (EndLocked(a_partition))
			endedCaptured.fetch_add(1, std::memory_order_relaxed);
	}

	Counts GetCounts()
	{
		return { copies.load(std::memory_order_relaxed), endedCaptured.load(std::memory_order_relaxed), endedFreed.load(std::memory_order_relaxed),
			watchedCount.load(std::memory_order_relaxed) };
	}
}
