#pragma once

#include "Features/DrawcallLimitFix/Core/Gpu/SceneTree.h"

#include <ankerl/unordered_dense.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

/**
* The scene's values on their way from the write hooks to the one lane that keeps them. No engine types, no engine reads and no locks.
*
* Every read of a value takes the next order of that value (ReadOrders), after the engine's write and before the read. So of two reads the one with
* the higher order has seen both writes, and it stays. A read that finds what the read before it found isn't logged.
*
* A write hook that knows its object reports its value (ObjectWrite). One that knows a key only, such as a reference, reads what the newest
* tree lists under it, and logs the key as well (KeyWrite). Each such call has a number, from the counter that numbers the attaches too, taken
* after the engine's write and before any read. The lane, which knows every attach, sees by it what a hook could not:
* - A value of an object that isn't in the world yet waits while an attach numbered below the read's end may be on its way. One with a higher
*   number reads the value itself. The call's number wouldn't do: an attach that read an older value can be numbered between the two, and
*   the hook that wrote the newer one logs nothing, because this read found it first.
* - A key's publish looked in a tree that may lack an object. When the object comes with a value read before that publish, the object is owed:
*   the next hook that names it reads it, or the main thread before its next cut.
*/
namespace DCLF::ScenePublish
{
	/** @brief a_key's value as a hook read it: the a_order-th read of it. */
	template <class V>
	struct ObjectWrite
	{
		const void* key = nullptr;
		std::uint64_t number = 0;
		// Taken after the read: an attach with a higher one read the value after this read did. An attach's own values need none.
		std::uint64_t after = 0;
		std::uint32_t order = 0;
		V value;
	};

	/**
	* @brief The orders of the reads of each value, and whether a read found what the one before it found. Values share slots by their address:
	* another value in between only makes a read look new. The kinds of one object have neighbouring slots, up to Near of them: they are often
	* read together, and the table is much larger than the cache.
	*
	* A read that repeats its predecessor's can be left out: going back from the newest read, each one left out equals the one before it, so
	* the last one that wasn't left out has the newest value. That needs no agreement between the threads. Whoever may hold nothing for the value
	* yet (an attach, a swapped-in property, a read that the lane asked for) has to log it all the same.
	*/
	template <std::size_t Slots, std::size_t Near = 4>
	class ReadOrders
	{
		static_assert((Slots & (Slots - 1)) == 0 && (Near & (Near - 1)) == 0 && Slots >= Near);

	public:
		/** @brief The order of a read of a_key's value of a_kind that follows this call. */
		std::uint32_t Next(const void* a_key, std::size_t a_kind)
		{
			// Acquire and release: each read comes after the writes before every lower order.
			return SlotOf(a_key, a_kind).taken.fetch_add(1, std::memory_order_acq_rel) + 1;
		}
		/** @brief The read numbered a_order found a value with a_hash, 64 bits that depend on the whole value. Whether the one before it did too. */
		bool Repeats(const void* a_key, std::size_t a_kind, std::uint32_t a_order, std::uint64_t a_hash)
		{
			const bool repeats = Follows(a_key, a_kind, a_order, a_hash);
			Note(a_key, a_kind, a_order, a_hash);
			return repeats;
		}
		/** @brief Repeats, with nothing noted yet. */
		bool Follows(const void* a_key, std::size_t a_kind, std::uint32_t a_order, std::uint64_t a_hash)
		{
			// Acquire, and release below: whoever goes by a read comes after what was done before it was noted.
			return SlotOf(a_key, a_kind).last.load(std::memory_order_acquire) == Mark(a_key, a_kind, a_order - 1, a_hash);
		}
		/** @brief What the read numbered a_order found, for the next one. One that a slower read overwrites only makes the next read look new. */
		void Note(const void* a_key, std::size_t a_kind, std::uint32_t a_order, std::uint64_t a_hash)
		{
			SlotOf(a_key, a_kind).last.store(Mark(a_key, a_kind, a_order, a_hash), std::memory_order_release);
		}

	private:
		struct Slot
		{
			std::atomic<std::uint64_t> last{ 0 };
			std::atomic<std::uint32_t> taken{ 0 };
		};
		static std::uint64_t Mix(std::uint64_t a_value)
		{
			a_value = (a_value ^ (a_value >> 32)) * 0xD6E8FEB86659FD93ull;
			a_value = (a_value ^ (a_value >> 32)) * 0xD6E8FEB86659FD93ull;
			return a_value ^ (a_value >> 32);
		}
		static std::uint64_t Mark(const void* a_key, std::size_t a_kind, std::uint32_t a_order, std::uint64_t a_hash)
		{
			return Mix(a_hash ^ Mix(reinterpret_cast<std::uintptr_t>(a_key) ^ Mix((std::uint64_t{ a_order } << 8) | a_kind)));
		}
		Slot& SlotOf(const void* a_key, std::size_t a_kind) { return slots[(Mix(reinterpret_cast<std::uintptr_t>(a_key)) & (Slots - 1) & ~(Near - 1)) + a_kind % Near]; }
		alignas(64) std::array<Slot, Slots> slots{};
	};

	/** @brief The calling thread's number. No other thread of the process ever has it: the system gives an ended thread's id to a new one. */
	inline std::uint32_t ThreadNumber()
	{
		static std::atomic<std::uint32_t> newest{ 0 };
		thread_local const std::uint32_t number = newest.fetch_add(1, std::memory_order_relaxed) + 1;
		return number;
	}

	/**
	* @brief A hook of thread (ThreadNumber) read what version's tree lists for key, and what that thread had attached itself, after number. under: everything
	* below the object key, whatever it answers to.
	*/
	struct KeyWrite
	{
		const void* key = nullptr;
		std::uint64_t number = 0;
		std::uint64_t version = 0;
		std::uint32_t thread = 0;
		bool under = false;
	};

	/** @brief Whether an attach may be under way: then a hook's version of the tree may lack an object whose value was read before the hook's write. */
	class AttachesUnderWay
	{
	public:
		/** @brief The attach numbered a_number is about to read its values. */
		void Begin(std::uint64_t a_number)
		{
			for (auto seen = newest.load(std::memory_order_relaxed); seen < a_number && !newest.compare_exchange_weak(seen, a_number, std::memory_order_seq_cst);) {}
			// Pairs with the one in None: either that hook finds this number, or the reads after this find what it wrote.
			std::atomic_thread_fence(std::memory_order_seq_cst);
		}
		/**
		* @brief After the hook's write. a_applied: every attach numbered below it is in the version that the hook reads, so it is read before the
		* version. True: what that version lacks is read after the write by the attach that brings it.
		*/
		bool None(std::uint64_t a_applied) const
		{
			std::atomic_thread_fence(std::memory_order_seq_cst);  // see Begin
			return newest.load(std::memory_order_relaxed) < a_applied;
		}

	private:
		std::atomic<std::uint64_t> newest{ 0 };
	};

	/**
	* @brief Whether the engine's world update has placed a_object: a_composed(object), whether its world is its parent's times its local, holds
	* from it up to a_top, the attached root. a_placed holds the objects of one attach that were. An answer is only good for a read that has its
	* order by then: an update may come at any moment, and its hook's read must not have the lower order. So no "no" is remembered.
	*/
	template <class Object, class Composed>
	bool Placed(const Object& a_object, const Object& a_top, ankerl::unordered_dense::set<const Object*>& a_placed, const Composed& a_composed)
	{
		if (a_placed.contains(&a_object))
			return true;
		if (!a_composed(a_object) || (&a_object != &a_top && a_object.parent && !Placed<Object>(*a_object.parent, a_top, a_placed, a_composed)))
			return false;
		a_placed.insert(&a_object);
		return true;
	}

	/** @brief An attached subtree's objects as its capture has them, and the keys its writers may name. */
	struct AttachedObjects
	{
		struct Object
		{
			const void* key = nullptr;
			std::uint32_t end = 0;  // past the last object below it
			bool geometry = false;
			bool watched = false;  // as SceneTree's Watched. The root of a reference's subtree may be too
		};
		std::vector<Object> objects;           // in the capture's order: an object, then everything below it
		std::vector<const void*> references;  // of the objects, sorted

		AttachedObjects() = default;
		template <class Nodes>
		explicit AttachedObjects(const Nodes& a_nodes)
		{
			Assign(a_nodes);
		}
		/** @brief a_nodes as TreeObjectsOf takes them, with the parent's key in each, in place of what was here. Its memory stays. */
		template <class Nodes>
		void Assign(const Nodes& a_nodes)
		{
			objects.clear(), references.clear(), above.clear();
			names = {};
			places = {};
			static thread_local std::vector<std::pair<std::uint32_t, const void*>> levels;  // the objects the walk is in, and their references
			above.reserve(16);
			objects.reserve(std::size(a_nodes));
			const auto leave = [&] {
				objects[levels.back().first].end = static_cast<std::uint32_t>(objects.size());
				levels.pop_back();
			};
			for (const auto& record : a_nodes) {
				while (!levels.empty() && objects[levels.back().first].key != record.parent)
					leave();
				const void* const reference = record.userData;
				const bool first = reference && (levels.empty() || levels.back().second != reference);
				if (first) {
					references.push_back(reference);
					Name(reference);
				}
				Name(record.key);
				levels.emplace_back(static_cast<std::uint32_t>(objects.size()), reference);
				const bool geometry = (record.kind & SceneCapture::kKindGeometry) != 0;
				objects.push_back({ record.key, 0, geometry, first || (record.kind & kWatchedKinds) });
			}
			while (!levels.empty())
				leave();
			std::ranges::sort(references);
			references.erase(std::ranges::unique(references).begin(), references.end());
		}

		/** @brief a_key is a parent above the root, or one's reference. */
		void AddAbove(const void* a_key)
		{
			above.push_back(a_key);
			Name(a_key);
		}

		/** @brief a_visit(object) for at least those that answer to a_key, or that are under it. */
		template <class Visit>
		void Answering(const void* a_key, Visit&& a_visit) const
		{
			const auto [word, bit] = NameOf(a_key);
			if (!(names[word] & bit))
				return;
			const auto within = [&](std::size_t a_begin, std::size_t a_end) { std::for_each(objects.begin() + static_cast<std::ptrdiff_t>(a_begin), objects.begin() + static_cast<std::ptrdiff_t>(a_end), a_visit); };
			if (std::ranges::find(above, a_key) != above.end() || std::ranges::binary_search(references, a_key))
				within(0, objects.size());
			else if (const auto at = Find(a_key); at < objects.size())
				within(at, objects[at].end);
		}

	private:
		/** @brief a_key's bit in names. */
		static std::pair<std::size_t, std::uint64_t> NameOf(const void* a_key)
		{
			const auto hash = (reinterpret_cast<std::uintptr_t>(a_key) >> 4) * 0x9E3779B97F4A7C15ull;
			return { hash >> 62, 1ull << ((hash >> 56) & 63) };
		}
		void Name(const void* a_key)
		{
			const auto [word, bit] = NameOf(a_key);
			names[word] |= bit;
		}
		/** @brief a_key's place in objects, or past the end. */
		std::size_t Find(const void* a_key) const
		{
			constexpr std::size_t kFew = 64;
			if (objects.size() <= kFew)
				return static_cast<std::size_t>(std::ranges::find(objects, a_key, &Object::key) - objects.begin());
			if (places.empty()) {
				places.reserve(objects.size());
				for (std::uint32_t at = 0; at < objects.size(); ++at)
					places.emplace(objects[at].key, at);
			}
			const auto it = places.find(a_key);
			return it != places.end() ? it->second : objects.size();
		}
		std::vector<const void*> above;  // the parents above the root and their references
		// A bit for each key there is. A load's hooks ask each attach that waits for the lane, and almost all have nothing for the key.
		std::array<std::uint64_t, 4> names{};
		mutable ankerl::unordered_dense::map<const void*, std::uint32_t> places;  // made when a large attach is first asked: its thread's alone
	};

	/**
	* @brief A hook's publish of a_key, after the engine's write and after a_number was taken: a_read(key, geometry, watched) for each object that
	* answers to it, or with a_under for each one below it, and the publish's log entry, which the lane needs unless no attach was under way (AttachesUnderWay). a_tree is the newest version, read after a_number,
	* or null. a_own(visit) visits the AttachedObjects of this thread's attaches that a_tree may lack: the engine updates what it attached
	* right after, usually before the lane has it.
	*/
	template <class Version, class Own, class Read>
	KeyWrite PublishKey(const void* a_key, bool a_under, std::uint64_t a_number, std::uint32_t a_thread, const Version* a_tree, Own&& a_own, Read&& a_read)
	{
		if (a_tree) {
			const auto read = [&](const auto& a_entry) { a_read(a_entry.key, a_entry.Geometry(), a_tree->Watched(a_entry)); };
			if (a_under)
				a_tree->KeptUnder(a_key, read);
			else
				a_tree->Answering(a_key, read);
		}
		a_own([&](const AttachedObjects& a_attached) {
			a_attached.Answering(a_key, [&](const AttachedObjects::Object& a_object) {
				if (a_object.geometry || a_object.watched)
					a_read(a_object.key, a_object.geometry, a_object.watched);
			});
		});
		return { a_key, a_number, a_tree ? a_tree->number : 0, a_thread, a_under };
	}

	/**
	* @brief The newest value of everything, the lane's alone. Types says what there is:
	* - Values, a std::tuple of the values by kind, and Writes, a std::tuple of what the hooks log.
	* - Of(std::type_identity<Write>): the ValueTarget of a write.
	* - Same(value, write, bytes), and Put(value, write, bytes), which makes it so.
	* - kNode, kPlace and kPointers, the kinds an object of the tree has. kPointers' value has Shared(visit), visit(kind, key) for each shared
	*   object it names. The other kinds are theirs: they exist while a geometry names them.
	* Out takes the changes: Write<Kind>(key, value, write, bytes), where write and bytes are what made it so, and Remove<Kind>(key). So a value can be
	* less than what was written, as long as Same knows it by that.
	*/
	struct ValueTarget
	{
		std::size_t kind = 0;
		std::size_t part = 0;  // a value whose parts have writers of their own has an order for each
	};
	inline constexpr std::size_t kMostParts = 3;

	template <class Types>
	class LatestValues
	{
		template <class W>
		static constexpr ValueTarget kTarget = Types::Of(std::type_identity<W>{});
		static constexpr bool OfObject(std::size_t a_kind) { return a_kind == Types::kNode || a_kind == Types::kPlace || a_kind == Types::kPointers; }

		template <class V>
		struct Held
		{
			V value{};
			struct
			{
				std::uint32_t order = 0;   // 0: no value yet
				std::uint64_t number = 0;  // the highest of the reads up to it: it has seen what was written before that
			} parts[kMostParts];
			std::uint32_t users = 0;
		};
		template <class>
		struct MapsOf;
		template <class... V>
		struct MapsOf<std::tuple<V...>>
		{
			using Type = std::tuple<ankerl::unordered_dense::segmented_map<const void*, Held<V>>...>;
		};
		template <class W>
		struct Waiting
		{
			ObjectWrite<W> write;
			std::vector<std::byte> bytes;
		};
		template <class>
		struct ListsOf;
		template <class... W>
		struct ListsOf<std::tuple<W...>>
		{
			using Type = std::tuple<std::vector<Waiting<W>>...>;
		};

	public:
		struct Counts
		{
			std::uint64_t taken = 0, same = 0, older = 0, waited = 0, refused = 0, keys = 0, keysChecked = 0, owed = 0;
		};
		Counts counts;

		/** @brief A value of the attach numbered a_write.number, whose message the tree has. */
		template <class W, class Out>
		void Seed(const ObjectWrite<W>& a_write, std::span<const std::byte> a_bytes, Out& a_out)
		{
			constexpr auto kind = kTarget<W>.kind;
			const bool added = std::get<kind>(maps).try_emplace(a_write.key).second;
			if constexpr (!OfObject(kind))
				if (added)
					unnamed.emplace_back(std::integral_constant<std::size_t, kind>{}, a_write.key);
			(void)Take(a_write, a_bytes, a_out, [] { return true; });
		}

		/**
		* @brief A hook's value. a_tree is the newest version. a_noEnds: no object in it waits to be taken apart (SceneTree::Ending), and Gone was
		* called for those that were, so whatever has a value here is in the world.
		*/
		template <class W, class Version, class Out>
		void Log(const ObjectWrite<W>& a_write, std::span<const std::byte> a_bytes, const Version& a_tree, bool a_noEnds, Out& a_out)
		{
			if (!TryLog(a_write, a_bytes, a_tree, a_noEnds, a_out)) {
				++counts.waited;
				std::get<std::vector<Waiting<W>>>(waiting).push_back({ a_write, { a_bytes.begin(), a_bytes.end() } });
			}
		}
		void Log(const KeyWrite& a_write)
		{
			++counts.keys;
			keys.push_back(a_write);
		}

		/**
		* @brief After the logs were taken. a_floor: every attach numbered below it is in a_tree, and was before the logs were taken; what waits for
		* one goes. a_entered(key) is what brought an object, and a_lastEntered the last version that brought anything.
		*/
		template <class Version, class Entered, class Out>
		void Settle(const Version& a_tree, std::uint64_t a_floor, std::uint64_t a_lastEntered, Entered&& a_entered, Out& a_out)
		{
			std::apply([&](auto&... a_list) { (Again(a_list, a_tree, a_floor, a_out), ...); }, waiting);
			std::erase_if(keys, [&](KeyWrite& a_write) {
				if (a_write.version < a_lastEntered) {
					++counts.keysChecked;
					const auto look = [&](const auto& a_entry) {
						// What its thread had attached itself, the hook read.
						const TreeEntered entered = a_entered(a_entry.key);
						if (entered.version <= a_write.version || (entered.thread == a_write.thread && entered.number < a_write.number))
							return;
						// One that isn't in the world may only lack the message of an object above it.
						const auto owe = [&]<std::size_t Kind>(std::integral_constant<std::size_t, Kind>) {
							if (std::get<Kind>(maps).contains(a_entry.key) || a_tree.InWorld(a_entry))
								Owe<Kind>(a_entry.key, a_write.number);
						};
						if (a_entry.Geometry())
							owe(std::integral_constant<std::size_t, Types::kPlace>{});
						if (a_tree.Watched(a_entry))
							owe(std::integral_constant<std::size_t, Types::kNode>{});
					};
					if (a_write.under)
						a_tree.KeptUnder(a_write.key, look);
					else
						a_tree.Answering(a_write.key, look);
				}
				// What came later than this version reads the value itself, or is numbered below the floor and is looked at now.
				a_write.version = (std::max)(a_write.version, a_tree.number);
				return a_write.number < a_floor;
			});
			// A swap's hold is open until all of it is logged, so the geometry that names one of these may still come while its value isn't below the floor.
			std::erase_if(unnamed, [&](const auto& a_which) {
				return std::visit([&]<std::size_t Kind>(std::integral_constant<std::size_t, Kind>) {
					auto& map = std::get<Kind>(maps);
					const auto it = map.find(a_which.second);
					if (it == map.end() || it->second.users)
						return true;
					if (std::ranges::max(it->second.parts, {}, [](const auto& a_part) { return a_part.number; }).number >= a_floor)
						return false;
					Drop<Kind>(a_which.second, a_out);
					return true;
				},
					a_which.first);
			});
		}

		/** @brief What became owed since the last call: an object's place, or its node's values. The object may not be one that has them any more. */
		struct OwedRead
		{
			const void* key = nullptr;
			bool place = false;
		};
		std::vector<OwedRead> TakeOwed() { return std::exchange(fresh, {}); }
		std::size_t Owed() const { return owed[0].size() + owed[1].size(); }

		/** @brief a_key was taken apart: it left the world, and no message that could bring it back is older than that. */
		template <class Out>
		void Gone(const void* a_key, Out& a_out)
		{
			for (auto& of : owed)
				of.erase(a_key);
			if (auto& pointers = std::get<Types::kPointers>(maps); pointers.contains(a_key))
				Release(pointers.find(a_key)->second.value);
			Drop<Types::kNode>(a_key, a_out);
			Drop<Types::kPlace>(a_key, a_out);
			Drop<Types::kPointers>(a_key, a_out);
		}

		/** @brief a_key's value, null without one. */
		template <std::size_t Kind>
		const auto* Find(const void* a_key) const
		{
			const auto& map = std::get<Kind>(maps);
			const auto it = map.find(a_key);
			return it != map.end() && it->second.parts[0].order ? &it->second.value : nullptr;
		}
		/** @brief What there is of the value that a_read, of which no log tells, found. Null without one. a_newer: a later read has come. */
		template <class W>
		const auto* Before(const ObjectWrite<W>& a_read, bool& a_newer) const
		{
			constexpr auto target = kTarget<W>;
			const auto& map = std::get<target.kind>(maps);
			const auto it = map.find(a_read.key);
			const bool held = it != map.end() && it->second.parts[0].order;
			a_newer = held && it->second.parts[target.part].order > a_read.order;
			return held ? &it->second.value : nullptr;
		}
		template <std::size_t Kind>
		std::size_t Size() const
		{
			return std::get<Kind>(maps).size();
		}
		std::size_t Waits() const
		{
			return keys.size() + std::apply([](const auto&... a_list) { return (a_list.size() + ...); }, waiting);
		}

	private:
		/** @brief False when a_write waits. a_may(): whether a new value may be taken now. */
		template <class W, class Out, class May>
		bool Take(const ObjectWrite<W>& a_write, std::span<const std::byte> a_bytes, Out& a_out, May&& a_may)
		{
			constexpr auto target = kTarget<W>;
			auto& map = std::get<target.kind>(maps);
			const auto it = map.find(a_write.key);
			if (it == map.end())
				return false;
			auto& held = it->second;
			auto& part = held.parts[target.part];
			const auto seen = [&] {
				part.number = (std::max)(part.number, a_write.number);
				Paid<target.kind>(a_write.key, a_write.number);
			};
			if (part.order > a_write.order) {
				++counts.older;
				seen();
				return true;
			}
			if (part.order && Types::Same(held.value, a_write.value, a_bytes)) {
				++counts.same;
				part.order = a_write.order;
				seen();
				return true;
			}
			if (!a_may())
				return false;
			++counts.taken;
			part.order = a_write.order;
			seen();
			if constexpr (target.kind == Types::kPointers) {
				// The new ones first, so that what both name stays.
				const auto before = held.value;
				Types::Put(held.value, a_write.value, a_bytes);
				held.value.Shared([&]<std::size_t Kind>(std::integral_constant<std::size_t, Kind>, const void* a_key) { ++std::get<Kind>(maps)[a_key].users; });
				Release(before);
			} else
				Types::Put(held.value, a_write.value, a_bytes);
			// Not before its first part has come.
			if (held.parts[0].order)
				a_out.template Write<target.kind>(a_write.key, held.value, a_write.value, a_bytes);
			return true;
		}
		template <class W, class Version, class Out>
		bool TryLog(const ObjectWrite<W>& a_write, std::span<const std::byte> a_bytes, const Version& a_tree, bool a_noEnds, Out& a_out)
		{
			constexpr auto kind = kTarget<W>.kind;
			if constexpr (OfObject(kind)) {
				const auto inWorld = [&] {
					const auto* entry = a_tree.Find(a_write.key);
					return entry && a_tree.InWorld(*entry);
				};
				// Walking up the tree for each value costs more than the value.
				if (Take(a_write, a_bytes, a_out, [&] { return a_noEnds || inWorld(); }))
					return true;
				if (std::get<kind>(maps).contains(a_write.key) || !inWorld())
					return false;
				// In the world, and its attach brought no value of this kind.
				(void)std::get<kind>(maps).try_emplace(a_write.key);
			}
			return Take(a_write, a_bytes, a_out, [] { return true; });
		}
		template <class W, class Version, class Out>
		void Again(std::vector<Waiting<W>>& a_list, const Version& a_tree, std::uint64_t a_floor, Out& a_out)
		{
			std::erase_if(a_list, [&](const Waiting<W>& a_waits) {
				if (TryLog(a_waits.write, a_waits.bytes, a_tree, false, a_out))
					return true;
				if (a_waits.write.after >= a_floor)
					return false;
				++counts.refused;
				// Out of the world, it needs no value before the attach that brings the next.
				Paid<kTarget<W>.kind>(a_waits.write.key, a_waits.write.number);
				return true;
			});
		}
		void Release(const std::tuple_element_t<Types::kPointers, typename Types::Values>& a_pointers)
		{
			a_pointers.Shared([&]<std::size_t Kind>(std::integral_constant<std::size_t, Kind>, const void* a_key) {
				auto& map = std::get<Kind>(maps);
				if (const auto it = map.find(a_key); it != map.end() && !--it->second.users)
					unnamed.emplace_back(std::integral_constant<std::size_t, Kind>{}, a_key);
			});
		}
		template <std::size_t Kind, class Out>
		void Drop(const void* a_key, Out& a_out)
		{
			if (std::get<Kind>(maps).erase(a_key))
				a_out.template Remove<Kind>(a_key);
		}
		/** @brief a_key's value has to be read after a_number: it is owed when the one there wasn't. */
		template <std::size_t Kind>
		void Owe(const void* a_key, std::uint64_t a_number)
		{
			const auto& map = std::get<Kind>(maps);
			if (const auto it = map.find(a_key); it != map.end() && it->second.parts[0].number >= a_number)
				return;
			auto [it, added] = owed[Kind == Types::kPlace].try_emplace(a_key, a_number);
			if (!added && it->second >= a_number)
				return;
			// A read that is under way for the last one may have come before this write.
			it->second = a_number;
			++counts.owed;
			fresh.push_back({ a_key, Kind == Types::kPlace });
		}
		template <std::size_t Kind>
		void Paid(const void* a_key, std::uint64_t a_number)
		{
			if constexpr (Kind == Types::kNode || Kind == Types::kPlace)
				if (auto& of = owed[Kind == Types::kPlace]; !of.empty())
					if (const auto it = of.find(a_key); it != of.end() && it->second <= a_number)
						of.erase(it);
		}

		typename MapsOf<typename Types::Values>::Type maps;
		typename ListsOf<typename Types::Writes>::Type waiting;
		std::vector<KeyWrite> keys;
		std::array<ankerl::unordered_dense::map<const void*, std::uint64_t>, 2> owed;  // nodes and places, with the number the read has to have
		std::vector<OwedRead> fresh;
		template <class>
		struct KindsOf;
		template <std::size_t... Kind>
		struct KindsOf<std::index_sequence<Kind...>>
		{
			using Type = std::variant<std::integral_constant<std::size_t, Kind>...>;
		};
		using AnyKind = typename KindsOf<std::make_index_sequence<std::tuple_size_v<typename Types::Values>>>::Type;
		std::vector<std::pair<AnyKind, const void*>> unnamed;  // shared objects that no geometry named when they were put here
	};
}
