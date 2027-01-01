#include "SkinPartitionWatch.h"

#include "SceneRenderer/EngineAccess/HookSites.h"
#include "SceneRenderer/EngineAccess/SkinMesh.h"

#include <ankerl/unordered_dense.h>

#include <atomic>
#include <mutex>

namespace SceneRenderer::SkinPartitionWatch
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
		// Every live copy, until its destructor. Under the lock.
		ankerl::unordered_dense::set<const void*> live;
		std::atomic<std::uint32_t> liveCount{ 0 };

		void Publish() { watchedCount.store(static_cast<std::uint32_t>(watched.size()), std::memory_order_relaxed); }

		/** @brief Ends the watch on a_copy, if any. Under the lock. */
		void EndLocked(const void* a_copy)
		{
			if (std::erase_if(watched, [&](const Watched& a_entry) { return a_entry.copy == a_copy; }))
				Publish();
		}

		void Note(const void* a_source, const void* a_copy)
		{
			std::lock_guard lock(mutex);
			Watched entry{ a_copy, { a_source } };
			for (const auto& other : watched)
				if (other.copy == a_source)
					entry.sources.insert(entry.sources.end(), other.sources.begin(), other.sources.end());
			// A new object at a freed copy's address: its watch ended with the free, so none is replaced here.
			EndLocked(a_copy);
			watched.push_back(std::move(entry));
			Publish();
			live.insert(a_copy);
			liveCount.store(static_cast<std::uint32_t>(live.size()), std::memory_order_relaxed);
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
				if (liveCount.load(std::memory_order_relaxed)) {
					std::lock_guard lock(mutex);
					EndLocked(a_this);
					if (live.erase(a_this))
						liveCount.store(static_cast<std::uint32_t>(live.size()), std::memory_order_relaxed);
				}
				SkinMesh::Forget(a_this);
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

	bool IsCopy(const void* a_partition)
	{
		if (!a_partition || !liveCount.load(std::memory_order_relaxed))
			return false;
		std::lock_guard lock(mutex);
		return live.contains(a_partition);
	}

	void Captured(const void* a_partition)
	{
		if (!a_partition || !Any())
			return;
		std::lock_guard lock(mutex);
		EndLocked(a_partition);
	}
}
