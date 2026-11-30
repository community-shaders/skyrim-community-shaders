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

	/** @brief Any thread. */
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
		Snapshot::Retire::AfterThisFrame(Snapshot::Retire::Lane::Engine, std::move(reference));
	}

	/** @brief Any thread. An owner whose last release may run the engine's destructors. */
	template <class T>
	void PushOwner(std::shared_ptr<T>&& a_owner)
	{
		if (a_owner)
			Snapshot::Retire::AfterThisFrame(Snapshot::Retire::Lane::Engine, std::move(a_owner));
	}

	/**
	 * @brief Any thread. A retired batch's engine references and owners. a_stamp was the last publication that held its node: once
	 * any of them is let go, releasedThrough covers it. The batch goes to the lane in slices (one owner or kReferenceSlice
	 * references each), so the lane's budget can spread a detached cell's teardown over updates: an owner can be a whole event batch.
	 * The first slice moves releasedThrough before it lets go of anything, and the lane lets go of a batch's slices in order.
	 */
	inline void PushRetired(std::uint64_t a_stamp, std::vector<RE::NiPointer<RE::NiRefObject>>&& a_references, std::vector<std::shared_ptr<void>>&& a_owners)
	{
		constexpr std::size_t kReferenceSlice = 64;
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
		for (auto& owner : a_owners) {
			slice->owners.push_back(std::move(owner));
			push();
		}
		for (std::size_t next = 0; next < a_references.size(); next += kReferenceSlice) {
			const std::size_t end = std::min(a_references.size(), next + kReferenceSlice);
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
