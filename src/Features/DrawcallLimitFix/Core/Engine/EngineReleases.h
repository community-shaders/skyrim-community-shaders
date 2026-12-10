#pragma once

#include "Snapshot/Retire.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <iterator>
#include <memory>
#include <vector>

namespace DCLF::EngineReleases
{
	/**
	 * DCLF's engine references go through the snapshot retire queue's engine lane (Snapshot/Retire.h, roadmap phase 6). They are let
	 * go on the main thread after the update's frame jobs, once the GPU finished the newest render frame begun when they were pushed.
	 * Dropping the last reference to a scene graph object runs the engine's destructors, which belong on its main thread with no engine
	 * job running beside them.
	 */

	// Scene work references go back through the retirement chain. A batch arrives here once no publication up to its node lives.
	// A reader that keeps only a publication's data, not its node, asks Alive. These are the newest publications pushed and released.
	inline std::atomic<std::uint64_t> pushedThrough{ 0 };
	inline std::atomic<std::uint64_t> releasedThrough{ 0 };

	/** @brief Any thread. Gathered with other single references into shared lane entries (Snapshot::Retire::Gather). */
	inline void Push(RE::NiPointer<RE::NiRefObject>&& a_reference)
	{
		/** @brief One engine reference, let go by the engine lane's drain. */
		struct Reference
		{
			RE::NiPointer<RE::NiRefObject> object;
			~Reference() { Snapshot::Retire::ReleaseEngine(object); }
		};
		if (!a_reference)
			return;
		auto reference = std::make_shared<Reference>();
		reference->object = std::move(a_reference);
		Snapshot::Retire::Gather(std::move(reference));
	}

	/**
	 * @brief Any thread. For a reference held only across an engine job's span (a writer's PRE to its POST), which nothing reads
	 * afterwards: dropped at once when another reference remains, since a decrement that is not the last runs no destructor. Only a
	 * last reference goes through the engine lane (Push). Animated cell roots are updated every frame, and their writers' holds would
	 * otherwise put hundreds of entries a frame on the lane.
	 */
	inline void Release(RE::NiPointer<RE::NiRefObject>&& a_reference)
	{
		auto* object = a_reference.get();
		if (!object)
			return;
		auto* count = reinterpret_cast<volatile long*>(&object->_refCount);
		for (long seen = *count; seen > 1;) {
			const long was = _InterlockedCompareExchange(count, seen - 1, seen);
			if (was == seen) {
				// Decremented already: the pointer is forgotten without its destructor's second decrement.
				std::construct_at(&a_reference);
				return;
			}
			seen = was;
		}
		Push(std::move(a_reference));
	}

	/** @brief Any thread. An owner whose last release may run the engine's destructors. */
	template <class T>
	void PushOwner(std::shared_ptr<T>&& a_owner)
	{
		if (a_owner)
			Snapshot::Retire::AfterThisFrame(Snapshot::Retire::Lane::Engine, std::move(a_owner));
	}

	/** @brief Any thread. A small owner pushed often, such as one material's reference: gathered like Push's references. */
	template <class T>
	void GatherOwner(std::shared_ptr<T>&& a_owner)
	{
		if (a_owner)
			Snapshot::Retire::Gather(std::move(a_owner));
	}

	/**
	 * @brief Any thread. A retired batch's engine references and owners. a_stamp was the last publication that held its node: once
	 * any of them is let go, releasedThrough covers it. The batch goes to the lane in slices of kSlice owners or kSlice references,
	 * so the lane's budget can spread a detached cell's teardown over updates. A cell's events are an owner each, and an animated
	 * cell retires a batch every update, so an owner a slice would put thousands of entries a second on the lane.
	 * The first slice moves releasedThrough before it lets go of anything, and the lane lets go of a batch's slices in order.
	 */
	inline void PushRetired(std::uint64_t a_stamp, std::vector<RE::NiPointer<RE::NiRefObject>>&& a_references, std::vector<std::shared_ptr<void>>&& a_owners)
	{
		constexpr std::size_t kSlice = 64;
		/** @brief Moves releasedThrough (the first slice), then lets go of its owners and references. Destroyed by the engine lane's drain. */
		struct Retired
		{
			std::uint64_t stamp = 0;  // the first slice's
			std::vector<RE::NiPointer<RE::NiRefObject>> references;
			std::vector<std::shared_ptr<void>> owners;

			~Retired()
			{
				std::uint64_t at = releasedThrough.load(std::memory_order_relaxed);
				while (at < stamp && !releasedThrough.compare_exchange_weak(at, stamp, std::memory_order_release, std::memory_order_relaxed)) {}
				owners.clear();
				for (auto& reference : references)
					Snapshot::Retire::ReleaseEngine(reference);
			}
		};
		std::uint64_t at = pushedThrough.load(std::memory_order_relaxed);
		while (at < a_stamp && !pushedThrough.compare_exchange_weak(at, a_stamp, std::memory_order_release, std::memory_order_relaxed)) {}
		const auto afterFrame = Snapshot::Retire::NewestFrame();
		auto slice = std::make_shared<Retired>();
		slice->stamp = a_stamp;
		const auto push = [&] {
			Snapshot::Retire::Push(Snapshot::Retire::Lane::Engine, std::move(slice), afterFrame);
			slice = std::make_shared<Retired>();
		};
		for (std::size_t next = 0; next < a_owners.size(); next += kSlice) {
			const std::size_t end = std::min(a_owners.size(), next + kSlice);
			slice->owners.assign(std::make_move_iterator(a_owners.begin() + next), std::make_move_iterator(a_owners.begin() + end));
			push();
		}
		for (std::size_t next = 0; next < a_references.size(); next += kSlice) {
			const std::size_t end = std::min(a_references.size(), next + kSlice);
			slice->references.assign(std::make_move_iterator(a_references.begin() + next), std::make_move_iterator(a_references.begin() + end));
			push();
		}
		// An empty batch still moves releasedThrough.
		if (slice->stamp)
			push();
	}

	/**
	 * @brief Whether no object a_publication names was released. Read in a copy group member or on the main thread: releases happen
	 * only after the update's frame jobs, on the main thread, after the update's copy group has ended.
	 */
	inline bool Alive(std::uint64_t a_publication) { return releasedThrough.load(std::memory_order_acquire) <= a_publication; }
}
