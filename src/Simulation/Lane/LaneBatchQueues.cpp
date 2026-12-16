// The Havok world's queue of constraints and its queue of actions each hold both those waiting to be added and those waiting to be
// removed. These hooks keep the two apart while the overlapped tail holds the world's add batch open (EntryBatchEnd).

#include "Simulation/Lane/LaneInternal.h"

#include "Utils/VersionedRelocation.h"

#include <algorithm>
#include <mutex>
#include <vector>

namespace Simulation::Lane::detail::Tail
{
	namespace
	{
		constexpr std::ptrdiff_t kWorldLock = 0xC598;
		constexpr std::ptrdiff_t kActionOwners = 0xC548;  // BSTArray<NiPointer<bhkAction>>: keeps queued and added actions' wrappers alive

		struct Offsets
		{
			std::ptrdiff_t addBatch;
			std::ptrdiff_t actions;
			std::ptrdiff_t constraints;
		};
		Offsets g_at{};

		template <class T>
		T& At(std::uintptr_t a_base, std::ptrdiff_t a_offset)
		{
			return *reinterpret_cast<T*>(a_base + a_offset);
		}

		/** @brief Whether a constraint (its owner) or an action (its world) is in a Havok world; both fields are at +0x10. */
		bool Attached(const RE::hkReferencedObject* a_object) { return At<void*>(reinterpret_cast<std::uintptr_t>(a_object), 0x10) != nullptr; }

		/** @brief The world's own lock, which its enqueues and flushes take too (a thread can take it again while it holds it). */
		class WorldLock
		{
		public:
			explicit WorldLock(std::uintptr_t a_world) :
				lock(At<RE::BSReadWriteLock>(a_world, kWorldLock)) { lock.LockForWrite(); }
			~WorldLock() { lock.UnlockForWrite(); }
			WorldLock(const WorldLock&) = delete;
			WorldLock& operator=(const WorldLock&) = delete;

		private:
			RE::BSReadWriteLock& lock;
		};

		struct Constraints
		{
			static constexpr std::ptrdiff_t kEntries = 0x340;
			static constexpr std::uint32_t kMax = 200;
			static std::uint32_t& Count(std::uintptr_t a_world) { return At<std::uint32_t>(a_world, g_at.constraints); }
			static void Cancelled(std::uintptr_t, RE::hkReferencedObject*) {}
		};

		struct Actions
		{
			static constexpr std::ptrdiff_t kEntries = 0x20;
			static constexpr std::uint32_t kMax = 100;
			static std::uint32_t& Count(std::uintptr_t a_world) { return At<std::uint32_t>(a_world, g_at.actions); }

			/** @brief The engine's enqueue lists the action's wrapper (+0x20) with the world, and its removal unlists it. */
			static void Cancelled(std::uintptr_t a_world, RE::hkReferencedObject* a_action)
			{
				const auto* wrapper = At<RE::NiRefObject*>(reinterpret_cast<std::uintptr_t>(a_action), 0x20);
				auto& owners = At<RE::BSTArray<RE::NiPointer<RE::NiRefObject>>>(a_world, kActionOwners);
				const auto it = std::ranges::find_if(owners, [&](const auto& a_owner) { return a_owner.get() == wrapper; });
				if (wrapper && it != owners.end())
					owners.erase(it);
			}
		};

		/**
		* @brief One of the two queues. The engine doesn't mark an entry as an add or a removal: the add flush adds the entries that
		* aren't attached, the remove flush removes those that are, and each then releases the whole queue. Main::Update ends an add
		* batch before the remove batch around it, so in the engine no add is left when the remove flush runs. With the add batch still
		* open, the remove flush would release the waiting adds, and a sign or lantern that just loaded would fall off its hook.
		*/
		template <class Queue>
		struct Split
		{
			using Object = RE::hkReferencedObject;

			static inline std::mutex s_lock;
			static inline std::vector<Object*> s_removals;  // queued as removals since the last remove flush; compared only, never read

			static bool IsRemoval(Object* a_object)
			{
				std::scoped_lock lock(s_lock);
				return std::ranges::find(s_removals, a_object) != s_removals.end();
			}

			static void ForgetRemovals()
			{
				std::scoped_lock lock(s_lock);
				s_removals.clear();
			}

			static Object** Entries(std::uintptr_t a_world) { return &At<Object*>(a_world, Queue::kEntries); }

			/** @brief Takes the entries a_take accepts out of the queue, with their references. The world's lock is held. */
			template <class Take>
			static std::vector<Object*> TakeOut(std::uintptr_t a_world, Take a_take)
			{
				auto* entries = Entries(a_world);
				auto& count = Queue::Count(a_world);
				const auto end = (std::min)(count, Queue::kMax);
				std::vector<Object*> taken;
				std::uint32_t kept = 0;
				for (std::uint32_t i = 0; i < end; ++i) {
					if (entries[i] && a_take(entries[i]))
						taken.push_back(entries[i]);
					else
						entries[kept++] = entries[i];
				}
				std::fill(entries + kept, entries + end, nullptr);
				count = kept;
				return taken;
			}

			static std::vector<Object*> TakeAdds(std::uintptr_t a_world)
			{
				return TakeOut(a_world, [](Object* a_object) { return !Attached(a_object) && !IsRemoval(a_object); });
			}

			static void PutBack(std::uintptr_t a_world, const std::vector<Object*>& a_adds)
			{
				auto& count = Queue::Count(a_world);
				std::ranges::copy(a_adds, Entries(a_world) + count);
				count += static_cast<std::uint32_t>(a_adds.size());
			}

			/** @brief The remove flush. It also runs on the tail's thread, at the Havok step's start. */
			struct RemoveFlush
			{
				static void thunk(std::uintptr_t a_world)
				{
					WorldLock lock(a_world);
					if (At<std::int32_t>(a_world, g_at.addBatch) == 0) {
						func(a_world);
						ForgetRemovals();
						return;
					}
					const auto adds = TakeAdds(a_world);
					func(a_world);
					ForgetRemovals();
					PutBack(a_world, adds);
					g_stats.queuedAddsKept.fetch_add(adds.size(), std::memory_order_relaxed);
				}
				static inline REL::Relocation<decltype(thunk)> func;
			};

			/**
			* @brief A removal. One whose add still waits cancels the add: the engine would take it for nothing to do (or, with no remove
			* batch open, remove something that isn't attached), and the add would go in afterwards.
			*/
			struct Remove
			{
				static bool thunk(std::uintptr_t a_world, Object* a_object)
				{
					if (!a_object)
						return func(a_world, a_object);
					WorldLock lock(a_world);
					if (At<std::int32_t>(a_world, g_at.addBatch) == 0)
						return func(a_world, a_object);
					if (!Attached(a_object)) {
						const auto adds = TakeOut(a_world, [&](Object* a_entry) { return a_entry == a_object; });
						if (adds.empty())
							return func(a_world, a_object);
						Queue::Cancelled(a_world, a_object);
						for (auto* add : adds)
							add->RemoveReference();
						g_stats.queuedAddsCancelled.fetch_add(1, std::memory_order_relaxed);
						return true;
					}
					if (Queue::Count(a_world) < Queue::kMax) {
						const bool result = func(a_world, a_object);
						// Still attached: queued, not removed on the spot.
						if (Attached(a_object)) {
							std::scoped_lock removals(s_lock);
							s_removals.push_back(a_object);
						}
						return result;
					}
					// The engine makes room in a full queue with a remove flush, which now leaves the adds in it.
					const auto adds = TakeAdds(a_world);
					const bool result = func(a_world, a_object);
					RemoveFlush::func(a_world);
					ForgetRemovals();
					PutBack(a_world, adds);
					return result;
				}
				static inline REL::Relocation<decltype(thunk)> func;
			};
		};
	}

	bool InstallBatchQueues()
	{
		g_at = Util::VersionedRelocation::IsAtLeastAE1799() ? Offsets{ 0xC6E0, 0xC6E8, 0xC6EC } : Offsets{ 0xC5D8, 0xC5E0, 0xC5E4 };
		stl::detour_thunk<Split<Actions>::RemoveFlush>(REL::RelocationID(76080, 77914));
		stl::detour_thunk<Split<Constraints>::RemoveFlush>(REL::RelocationID(76081, 77915));
		stl::detour_thunk<Split<Actions>::Remove>(REL::RelocationID(76014, 77847));
		stl::detour_thunk<Split<Constraints>::Remove>(REL::RelocationID(76015, 77848));
		return Split<Actions>::RemoveFlush::func.address() && Split<Constraints>::RemoveFlush::func.address() &&
		       Split<Actions>::Remove::func.address() && Split<Constraints>::Remove::func.address();
	}
}
