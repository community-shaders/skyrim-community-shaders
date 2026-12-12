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
	 * DCLF's engine references go through the snapshot retire queue's engine lane (Snapshot/Retire.h, roadmap phase 6). The main
	 * thread's drain takes them after the update's frame jobs, once the GPU finished the newest render frame begun when they were
	 * pushed, and hands them to a worker, which only decrements. Dropping the last reference to a scene graph object runs the engine's
	 * destructors, which belong on its main thread with no engine job running beside them: the last ones go back to the lane.
	 */

	// Scene work references go back through the retirement chain. A batch arrives here once no publication up to its node lives.
	// A reader that keeps only a publication's data, not its node, asks Alive. These are the newest publications pushed and released.
	inline std::atomic<std::uint64_t> pushedThrough{ 0 };
	inline std::atomic<std::uint64_t> releasedThrough{ 0 };

	/** @brief Any thread. Gathered with other single references into shared lane entries (Snapshot::Retire::Gather). */
	inline void Push(RE::NiPointer<RE::NiRefObject>&& a_reference)
	{
		if (a_reference)
			Snapshot::Retire::Gather(std::move(a_reference));
	}

	/**
	 * @brief Any thread. For a reference held only across an engine job's span (a writer's PRE to its POST), which nothing reads
	 * afterwards: dropped at once when another reference remains, since a decrement that is not the last runs no destructor. Only a
	 * last reference goes through the engine lane (Push). Animated cell roots are updated every frame, and their writers' holds would
	 * otherwise put hundreds of entries a frame on the lane.
	 */
	inline void Release(RE::NiPointer<RE::NiRefObject>&& a_reference)
	{
		if (a_reference && !Snapshot::Retire::ReleaseUnlessLast(a_reference))
			Push(std::move(a_reference));
	}

	/** @brief Any thread. Many engine references at once. */
	inline void PushReferences(std::vector<RE::NiPointer<RE::NiRefObject>>&& a_references)
	{
		struct References
		{
			std::vector<RE::NiPointer<RE::NiRefObject>> objects;
			~References() { Snapshot::Retire::ReleaseOnWorker(std::move(objects)); }
		};
		if (a_references.empty())
			return;
		auto references = std::make_shared<References>();
		references->objects = std::move(a_references);
		Snapshot::Retire::AfterThisFrame(Snapshot::Retire::Lane::Engine, std::move(references));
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
	 * any of them is let go, releasedThrough covers it. a_plain are owners of memory that holds no engine reference.
	 * The references and the plain owners are one entry on the lane, which hands them to the worker. The owners, whose release may run
	 * the engine's destructors, go in slices of kSlice, so the lane's budget can spread them over updates.
	 * The first entry moves releasedThrough before it lets go of anything, and the lane lets go of a batch's entries in order.
	 */
	inline void PushRetired(std::uint64_t a_stamp, std::vector<RE::NiPointer<RE::NiRefObject>>&& a_references, std::vector<std::shared_ptr<void>>&& a_owners,
		std::vector<std::shared_ptr<void>>&& a_plain)
	{
		constexpr std::size_t kSlice = 64;
		/** @brief Moves releasedThrough (the first entry), then lets go of what it holds. Destroyed by the engine lane's drain. */
		struct Retired
		{
			std::uint64_t stamp = 0;  // the first entry's
			std::vector<RE::NiPointer<RE::NiRefObject>> references;
			std::vector<std::shared_ptr<void>> owners, plain;

			~Retired()
			{
				std::uint64_t at = releasedThrough.load(std::memory_order_relaxed);
				while (at < stamp && !releasedThrough.compare_exchange_weak(at, stamp, std::memory_order_release, std::memory_order_relaxed)) {}
				Snapshot::Retire::ReleaseOnWorker(std::move(references), std::move(plain));
				owners.clear();
			}
		};
		std::uint64_t at = pushedThrough.load(std::memory_order_relaxed);
		while (at < a_stamp && !pushedThrough.compare_exchange_weak(at, a_stamp, std::memory_order_release, std::memory_order_relaxed)) {}
		const auto afterFrame = Snapshot::Retire::NewestFrame();
		auto entry = std::make_shared<Retired>();
		entry->stamp = a_stamp;
		entry->references = std::move(a_references);
		entry->plain = std::move(a_plain);
		std::size_t next = 0;
		do {
			const std::size_t end = std::min(a_owners.size(), next + kSlice);
			entry->owners.assign(std::make_move_iterator(a_owners.begin() + next), std::make_move_iterator(a_owners.begin() + end));
			Snapshot::Retire::Push(Snapshot::Retire::Lane::Engine, std::move(entry), afterFrame);
			entry = std::make_shared<Retired>();
			next = end;
		} while (next < a_owners.size());
	}

	/**
	 * @brief Whether no object a_publication names was released. Read in a copy group member or on the main thread: releasedThrough
	 * moves only after the update's frame jobs, on the main thread, after the update's copy group has ended, and no reference it covers
	 * is dropped before that. A reader that saw it alive reads before the worker's first decrement.
	 */
	inline bool Alive(std::uint64_t a_publication) { return releasedThrough.load(std::memory_order_acquire) <= a_publication; }
}
