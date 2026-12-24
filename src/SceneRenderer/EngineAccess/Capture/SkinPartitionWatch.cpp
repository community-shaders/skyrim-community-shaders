#include "SkinPartitionWatch.h"

#include "SceneRenderer/EngineAccess/Capture/SceneCapture.h"
#include "SceneRenderer/EngineAccess/Capture/SceneEvents.h"
#include "SceneRenderer/EngineAccess/EngineReleases.h"
#include "SceneRenderer/EngineAccess/HookSites.h"
#include "SceneRenderer/EngineAccess/LiveReads.h"
#include "SceneRenderer/EngineAccess/SkinMesh.h"
#include "RenderGraph/FrameAnchors.h"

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
		std::atomic<std::uint64_t> copies{ 0 };
		std::atomic<std::uint64_t> endedCaptured{ 0 };
		std::atomic<std::uint64_t> endedFreed{ 0 };
		// Every live copy, until its destructor. Under the lock.
		ankerl::unordered_dense::set<const void*> live;
		std::atomic<std::uint32_t> liveCount{ 0 };

		/** @brief A geometry the sampling job named, held for the main thread's check, and the partition its plan holds. */
		struct Holder
		{
			RE::NiPointer<RE::BSGeometry> geometry;
			const void* planned = nullptr;
		};
		std::mutex holderLock;
		std::vector<Holder> holders;
		// Main thread only: the partition each geometry was last captured again with. Emptied when no copy is watched.
		ankerl::unordered_dense::map<const void*, const void*> recaptured;
		std::atomic<std::uint64_t> holdersCaptured{ 0 };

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
					if (EndLocked(a_this))
						endedFreed.fetch_add(1, std::memory_order_relaxed);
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

	void NoteHolder(const RE::BSGeometry* a_geometry, const void* a_planned)
	{
		if (!a_geometry || !a_planned)
			return;
		std::lock_guard lock(holderLock);
		for (auto& holder : holders)
			if (holder.geometry.get() == a_geometry) {
				holder.planned = a_planned;
				return;
			}
		// The caller's item holds the geometry, so taking a reference here is safe on any thread.
		holders.push_back({ RE::NiPointer<RE::BSGeometry>(const_cast<RE::BSGeometry*>(a_geometry)), a_planned });
	}

	void CheckHolders()
	{
		if (!::FrameAnchors::IsMainThread())
			return;
		std::vector<Holder> taken;
		{
			std::lock_guard lock(holderLock);
			taken.swap(holders);
		}
		if (!Any())
			recaptured.clear();
		if (taken.empty())
			return;
		// skee's stores and the engine's skin writers run on this thread, so these reads are a write point's.
		const Engine::LiveReads::HookScope hook;
		for (auto& holder : taken) {
			auto* geometry = holder.geometry.get();
			const auto* skin = geometry->GetGeometryRuntimeData().skinInstance.get();
			const void* now = skin ? skin->skinPartition.get() : nullptr;
			if (!now || now == holder.planned) {
				recaptured.erase(geometry);
				continue;
			}
			// Once per new partition: the plan takes the new one a few frames later, and the job names the geometry until then.
			auto [it, inserted] = recaptured.try_emplace(geometry, now);
			if (!inserted && it->second == now)
				continue;
			it->second = now;
			using G = SceneCapture::GeometryRecord;
			Scene::PushGeometryUpdate(geometry, G::kSkin | G::kRenderer);
			// A RaceMenu slider drag makes one per shape per step, so log only the first few.
			if (holdersCaptured.fetch_add(1, std::memory_order_relaxed) < 8)
				logger::info("[DCLF] skin partition of {} replaced outside the engine's writers ({:p} -> {:p}): captured again",
					geometry->name.c_str(), holder.planned, now);
		}
		// The last reference to a geometry goes back through the engine lane, as every other DCLF reference does.
		for (auto& holder : taken)
			EngineReleases::Push(RE::NiPointer<RE::NiRefObject>(std::move(holder.geometry)));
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
