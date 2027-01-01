#pragma once

#include "SceneRenderer/Gpu/SceneTree.h"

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
 * The scene's values on their way from the write hooks to the lane that keeps them. No engine types and no locks.
 *
 * Every read of a value takes the value's next order (ReadOrders) after the engine's write and before the read. So of two reads the one with
 * the higher order has seen both writes, and it stays. A read that repeats the one before isn't logged. It may rely on that one only once the
 * log has it: a cut that comes right after the second hook would else miss a value whose hook is over.
 *
 * A hook that knows its object logs an ObjectWrite. One that knows only a key reads what the newest tree lists under it and also logs a
 * KeyWrite. Both have a number from the attaches' counter, by which the lane finds what a hook missed:
 * - A value of an object not yet in the world waits while an attach numbered below the read's end may be on its way. A higher one reads the
 *   value itself. The call's number wouldn't do: an attach numbered between the two may have read an older value, and the hook that
 *   wrote the newer one logs nothing, because this read found it first.
 * - A key's publish may miss an object the tree lacks. If that object comes with a value read before the publish, it is owed: the next hook
 *   that names it reads it, or the main thread before its next cut.
 */
namespace SceneRenderer::ScenePublish
{
	template <class V>
	struct ObjectWrite
	{
		const void* key = nullptr;
		std::uint64_t number = 0;
		// Taken after the read: an attach with a higher one read the value later. An attach's own values need none.
		std::uint64_t after = 0;
		std::uint32_t order = 0;
		V value;
	};

	/**
	 * @brief The orders of each value's reads, and whether a read found what the one before it found. Values share slots by address, and one
	 * in between only makes a read look new. An object's kinds have neighbouring slots, since they are often read together.
	 *
	 * A repeated read need not be logged: the last logged one has the newest value. Whoever may hold nothing yet (an attach, a swapped-in
	 * property, a read the lane asked for) has to log it all the same.
	 */
	template <std::size_t Slots, std::size_t Near = 4>
	class ReadOrders
	{
		static_assert((Slots & (Slots - 1)) == 0 && (Near & (Near - 1)) == 0 && Slots >= Near);

	public:
		/** @brief Call before the read. */
		std::uint32_t Next(const void* a_key, std::size_t a_kind)
		{
			// Each read comes after the writes before every lower order.
			return SlotOf(a_key, a_kind).taken.fetch_add(1, std::memory_order_acq_rel) + 1;
		}
		/** @brief Whether read a_order found the same as the one before it, which was noted. a_hash must depend on the whole value. */
		bool Follows(const void* a_key, std::size_t a_kind, std::uint32_t a_order, std::uint64_t a_hash)
		{
			// Pairs with Note: what was done before a read was noted is seen by whoever relies on it.
			return SlotOf(a_key, a_kind).last.load(std::memory_order_acquire) == Mark(a_key, a_kind, a_order - 1, a_hash);
		}
		/**
		 * @brief Call once a cut would find the read's value, or the one it repeats. A slower read may overwrite a newer one's, which only makes the
		 * next read look new.
		 */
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

	/** @brief A value read by ReadInOrder. */
	template <class W>
	struct OrderedRead
	{
		ObjectWrite<W> write;
		std::span<const std::byte> bytes;  // until this thread's next read
		std::uint64_t hash = 0;
		bool repeats = false;
	};
	/**
	 * @brief a_key's next read. a_read(bytes) returns the value and may set bytes that come with it. Types::kSlot<W> tells a_orders the kinds of
	 * values apart, and Types::Hash(value, bytes) depends on all of both. The read isn't noted.
	 */
	template <class Types, class Orders, class Read>
	auto ReadInOrder(Orders& a_orders, const void* a_key, std::uint64_t a_number, Read&& a_read)
	{
		using W = std::invoke_result_t<Read&, std::span<const std::byte>&>;
		constexpr auto slot = Types::template kSlot<W>;
		OrderedRead<W> found{ { a_key, a_number } };
		found.write.order = a_orders.Next(a_key, slot);
		found.write.value = a_read(found.bytes);
		found.hash = Types::Hash(found.write.value, found.bytes);
		found.repeats = a_orders.Follows(a_key, slot, found.write.order, found.hash);
		return found;
	}
	/**
	 * @brief A hook's read of a_key, for the lane. Returns whether it was logged. a_always: the lane may have nothing for it yet, so a repeated
	 * read is logged too. a_next() takes the next of the attaches' numbers.
	 */
	template <class Types, class Logs, class Orders, class Number, class Read>
	bool LogRead(Orders& a_orders, const void* a_key, std::uint64_t a_number, bool a_always, Number&& a_next, Read&& a_read)
	{
		auto found = ReadInOrder<Types>(a_orders, a_key, a_number, a_read);
		const bool logs = !found.repeats || a_always;
		if (logs) {
			found.write.after = a_next();
			(void)Logs::Append(found.write, found.bytes);
		}
		// Only now that the log has the value: whoever finds the same from here on logs nothing.
		a_orders.Note(a_key, Types::template kSlot<decltype(found.write.value)>, found.write.order, found.hash);
		return logs;
	}

	/** @brief Unlike the system's thread ids, never given to another thread. */
	inline std::uint32_t ThreadNumber()
	{
		static std::atomic<std::uint32_t> newest{ 0 };
		thread_local const std::uint32_t number = newest.fetch_add(1, std::memory_order_relaxed) + 1;
		return number;
	}

	/** @brief A hook read what version's tree lists for key, and what its thread had attached itself. under: everything below key. */
	struct KeyWrite
	{
		const void* key = nullptr;
		std::uint64_t number = 0;
		std::uint64_t version = 0;
		std::uint32_t thread = 0;
		bool under = false;
	};

	/** @brief Whether an attach may be under way, whose object a hook's version of the tree may lack. */
	class AttachesUnderWay
	{
	public:
		/** @brief Before the attach reads its values. */
		void Begin(std::uint64_t a_number)
		{
			for (auto seen = newest.load(std::memory_order_relaxed); seen < a_number && !newest.compare_exchange_weak(seen, a_number, std::memory_order_seq_cst);) {}
			// Pairs with None: either that hook finds this number, or the reads after this find what it wrote.
			std::atomic_thread_fence(std::memory_order_seq_cst);
		}
		/** @brief After the hook's write. a_applied, read before the hook's version: every attach numbered below it is in that version. */
		bool None(std::uint64_t a_applied) const
		{
			std::atomic_thread_fence(std::memory_order_seq_cst);
			return newest.load(std::memory_order_relaxed) < a_applied;
		}

	private:
		std::atomic<std::uint64_t> newest{ 0 };
	};

	/**
	 * @brief Whether the engine's world update has placed a_object: a_composed (world is the parent's world times local) holds from it up to
	 * a_top. The answer is good only for a read that already has its order, since an update may come at any moment. So no "no" is remembered.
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

	/**
	 * @brief Whether a_object still hangs under the node a_key, or a node with that reference: a_reference(node). The tree may list one that left,
	 * whose properties another thread may be swapping. a_last is one hook's: the last parent this was true for.
	 */
	template <class Object, class ReferenceOf>
	bool HangsUnder(const Object& a_object, const void* a_key, const void*& a_last, const ReferenceOf& a_reference)
	{
		const auto is = [&](const Object& a_at) { return &a_at == a_key || a_reference(a_at) == a_key; };
		if (is(a_object))
			return true;
		const Object* const parent = a_object.parent;  // lifetime-ok: in a write hook
		if (parent && parent == a_last)
			return true;
		for (const Object* at = parent; at; at = at->parent)  // lifetime-ok: in a write hook
			if (is(*at)) {
				a_last = parent;
				return true;
			}
		return false;
	}

	/** @brief An attached subtree, and the keys its writers may name. */
	struct AttachedObjects
	{
		struct Object
		{
			const void* key = nullptr;
			std::uint32_t end = 0;  // past the last object below it
			bool geometry = false;
			bool watched = false;
		};
		std::vector<Object> objects;          // depth first
		std::vector<const void*> references;  // sorted

		AttachedObjects() = default;
		template <class Nodes>
		explicit AttachedObjects(const Nodes& a_nodes)
		{
			Assign(a_nodes);
		}
		/** @brief a_nodes as TreeObjectsOf takes them, with the parent's key in each. Keeps the memory. */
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

		/** @brief a_key: a parent above the root, or one's reference. */
		void AddAbove(const void* a_key)
		{
			above.push_back(a_key);
			Name(a_key);
		}

		/** @brief Visits at least the objects that answer to a_key or are under it. */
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
		/** @brief Past the end when it isn't there. */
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
		// A bit per key. A load's hooks ask every attach that waits for the lane, and almost none has the key.
		std::array<std::uint64_t, 4> names{};
		mutable ankerl::unordered_dense::map<const void*, std::uint32_t> places;  // made when a large attach is first asked, by its own thread
	};

	/**
	 * @brief A hook's publish of a_key, after the engine's write. Calls a_read(key, geometry, watched) for each object that answers to it, or
	 * with a_under for each below it. Returns the log entry, which the lane needs unless no attach was under way.
	 * @param a_tree the newest version, read after a_number was taken, or null.
	 * @param a_own visits this thread's attaches that a_tree may lack, since the engine updates what it attached right after.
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
	 * @brief PublishKey with all that has to come before it. Returns whether no attach was under way, so that the lane needs no KeyWrite.
	 * a_hook has:
	 * - DropTaken(), which lets go of this thread's attaches that the newest version has.
	 * - Applied(): every attach numbered below it is in the newest version.
	 * - WithTree(body), which calls body with the newest version, or null, and holds it meanwhile.
	 * - Own(visit) and Object(key, geometry, watched), which are PublishKey's a_own and a_read.
	 * - Log(KeyWrite).
	 * @param a_number taken after the engine's write.
	 */
	template <class Hook>
	bool PublishWritten(Hook& a_hook, const void* a_key, bool a_under, std::uint64_t a_number, std::uint32_t a_thread, const AttachesUnderWay& a_attaching)
	{
		// Both before the version is read, which then has the attaches that were dropped and those that count as done.
		a_hook.DropTaken();
		const bool none = a_attaching.None(a_hook.Applied());
		a_hook.WithTree([&](const auto* a_tree) {
			const auto write = PublishKey(
				a_key, a_under, a_number, a_thread, a_tree, [&](auto&& a_visit) { a_hook.Own(a_visit); },
				[&](const void* a_object, bool a_geometry, bool a_watched) { a_hook.Object(a_object, a_geometry, a_watched); });
			if (!none)
				a_hook.Log(write);
		});
		return none;
	}

	/**
	 * @brief A hook's publish of a geometry whose pointers were swapped. The caller holds its number until this returns: the lane keeps the
	 * values of a property nothing names yet while the floor is below that number. a_shared(pointers) logs the values of what they name.
	 */
	template <class ReadPointers, class LogShared, class LogPointers>
	void PublishSwap(ReadPointers&& a_read, LogShared&& a_shared, LogPointers&& a_logPointers)
	{
		a_shared(a_read());
		// This reads them again: another swap may have come since, and that one's hook logs what it brought.
		a_logPointers();
	}

	/**
	 * @brief Reads the values that attach a_number's message brings. a_attach has:
	 * - Objects(), its AttachedObjects::objects.
	 * - Node(key), Pointers(key) and Place(key, updated, bytes), which read an object's values, and HasPlace(key), whether a geometry's is read.
	 * - Updated(key), whether the engine's world update has placed the object (Placed).
	 * - Shared(pointers, seed), which calls seed(key, read) for the values of what the pointers name.
	 * - Add(OrderedRead), which keeps a value for the message.
	 */
	template <class Types, class Orders, class Attach>
	void SeedAttach(AttachesUnderWay& a_attaching, Orders& a_orders, std::uint64_t a_number, Attach& a_attach)
	{
		using Bytes = std::span<const std::byte>;
		a_attaching.Begin(a_number);
		const auto seed = [&](const void* a_key, auto&& a_read) {
			// The lane may hold nothing for it, so what repeats the last read goes too. It isn't noted, since the message is sent later: the next
			// hook logs what it finds, even the same.
			const auto found = ReadInOrder<Types>(a_orders, a_key, a_number, a_read);
			a_attach.Add(found);
			return found.write.value;
		};
		for (const auto& object : a_attach.Objects()) {
			const void* const key = object.key;
			if (object.watched)
				(void)seed(key, [&](Bytes&) { return a_attach.Node(key); });
			if (!object.geometry)
				continue;
			if (a_attach.HasPlace(key))
				(void)seed(key, [&](Bytes& a_bytes) {
					// Asked after the read has its order, and before the place is read.
					const bool updated = a_attach.Updated(key);
					return a_attach.Place(key, updated, a_bytes);
				});
			const auto pointers = seed(key, [&](Bytes&) { return a_attach.Pointers(key); });
			a_attach.Shared(pointers, seed);
		}
	}

	/**
	 * @brief The newest value of everything, for the lane alone. Types says what there is:
	 * - Values and Writes, tuples of the values by kind and of what the hooks log. Of(std::type_identity<Write>) is a write's ValueTarget.
	 * - Same(value, write, bytes), and Put(value, write, bytes), which makes it so.
	 * - kNode, kPlace and kPointers, the kinds of a tree object. kPointers' value has Shared(visit) for the shared objects it names, which are
	 *   the other kinds. They exist while a geometry names them.
	 * Out takes the changes: Write<Kind>(key, value, write, bytes) and Remove<Kind>(key).
	 */
	struct ValueTarget
	{
		std::size_t kind = 0;
		std::size_t part = 0;  // a value whose parts have different writers has an order for each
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
				std::uint64_t number = 0;  // the highest number of the reads up to it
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
			std::uint64_t same = 0, older = 0, waited = 0, refused = 0, owed = 0;
		};
		Counts counts;

		/** @brief A value from attach a_write.number, which the tree has. */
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

		/** @brief A hook's value. a_noEnds: no object in the newest tree waits to be taken apart, so whatever has a value here is in the world. */
		template <class W, class Version, class Out>
		void Log(const ObjectWrite<W>& a_write, std::span<const std::byte> a_bytes, const Version& a_tree, bool a_noEnds, Out& a_out)
		{
			if (!TryLog(a_write, a_bytes, a_tree, a_noEnds, a_out)) {
				++counts.waited;
				std::get<std::vector<Waiting<W>>>(waiting).push_back({ a_write, { a_bytes.begin(), a_bytes.end() } });
			}
		}
		void Log(const KeyWrite& a_write) { keys.push_back(a_write); }

		/**
		 * @brief After the logs were taken. a_floor: every attach numbered below it was in a_tree before that, so what waits for one goes.
		 * a_entered(key) is what brought an object, and a_lastEntered the last version that brought anything.
		 */
		template <class Version, class Entered, class Out>
		void Settle(const Version& a_tree, std::uint64_t a_floor, std::uint64_t a_lastEntered, Entered&& a_entered, Out& a_out)
		{
			std::apply([&](auto&... a_list) { (Again(a_list, a_tree, a_floor, a_out), ...); }, waiting);
			std::erase_if(keys, [&](KeyWrite& a_write) {
				if (a_write.version < a_lastEntered) {
					const auto look = [&](const auto& a_entry) {
						// The hook read what its thread had attached itself.
						const TreeEntered entered = a_entered(a_entry.key);
						if (entered.version <= a_write.version || (entered.thread == a_write.thread && entered.number < a_write.number))
							return;
						// One not in the world may only lack the message of an object above it.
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
				// What came later reads the value itself, or is numbered below the floor and is looked at now.
				a_write.version = (std::max)(a_write.version, a_tree.number);
				return a_write.number < a_floor;
			});
			// A swap's hold is open until all of it is logged, so until the floor passes, the geometry that names one of these may still come.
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

		/** @brief An object's place or its node's values. The object may have none any more. */
		struct OwedRead
		{
			const void* key = nullptr;
			bool place = false;
		};
		std::vector<OwedRead> TakeOwed() { return std::exchange(fresh, {}); }
		std::size_t Owed() const { return owed[0].size() + owed[1].size(); }

		/** @brief a_key was taken apart, and no older message can bring it back. */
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

		/** @brief Null without a value. */
		template <std::size_t Kind>
		const auto* Find(const void* a_key) const
		{
			const auto& map = std::get<Kind>(maps);
			const auto it = map.find(a_key);
			return it != map.end() && it->second.parts[0].order ? &it->second.value : nullptr;
		}
		/** @brief The value before a_read, which no log tells of. Null without one. a_newer: a later read has come. */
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
				if (Take(a_write, a_bytes, a_out, [&] { return a_noEnds || inWorld(); }))
					return true;
				if (std::get<kind>(maps).contains(a_write.key) || !inWorld())
					return false;
				// In the world, but its attach brought no value of this kind.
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
		/** @brief a_key's value has to be read after a_number. */
		template <std::size_t Kind>
		void Owe(const void* a_key, std::uint64_t a_number)
		{
			const auto& map = std::get<Kind>(maps);
			if (const auto it = map.find(a_key); it != map.end() && it->second.parts[0].number >= a_number)
				return;
			auto [it, added] = owed[Kind == Types::kPlace].try_emplace(a_key, a_number);
			if (!added && it->second >= a_number)
				return;
			// A read under way for the last one may have come before this write.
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
		std::array<ankerl::unordered_dense::map<const void*, std::uint64_t>, 2> owed;  // nodes and places, with the number the read must have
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

	// ---- The lane's pass ----

	/**
	 * @brief Takes the messages and the logs that came. Returns whether no message is left.
	 * @param a_floor() every attach numbered below it was sent before the call.
	 * @param a_mark() notes where the logs end.
	 * @param a_messages(floor) applies messages, publishes the tree and returns whether none is left.
	 * @param a_gone() drops the values of what the tree took apart.
	 * @param a_logs(floor) takes the logs up to the mark (TakeHookLogs).
	 */
	template <class Floor, class Mark, class Messages, class Gone, class TakeLogs>
	bool TakeHookWrites(Floor&& a_floor, Mark&& a_mark, Messages&& a_messages, Gone&& a_gone, TakeLogs&& a_logs)
	{
		// In this order: every attach numbered below the floor is among the messages, and what an object's hooks logged before its detach's message
		// was sent doesn't come before that message.
		const std::uint64_t floor = a_floor();
		a_mark();
		const bool done = a_messages(floor);
		a_gone();
		if (done)
			a_logs(floor);
		return done;
	}
	/** @brief Ends TakeHookWrites' a_messages. a_applied() stores the floor that hooks read before the version. a_all: no message is left. */
	template <class Tree, class LetGo, class Applied>
	void PublishApplied(Tree& a_tree, bool a_all, LetGo&& a_letGo, Applied&& a_applied)
	{
		a_tree.Publish(a_letGo);
		// After the version, so whoever reads the floor finds this version or a newer one.
		if (a_all)
			a_applied();
	}
	/**
	 * @brief Takes what was logged before the last Logs::Mark. a_tree has every message sent before that, published, and Gone was called for
	 * what it took apart. a_floor: every attach numbered below it is one of those messages.
	 */
	template <class Logs, class Types, class Tree, class Out>
	void TakeHookLogs(LatestValues<Types>& a_latest, const Tree& a_tree, std::uint64_t a_floor, Out& a_out)
	{
		const auto& version = a_tree.Last();
		const bool noEnds = !a_tree.Ending();
		(void)Logs::TakeMarked([&]<class W>(const W& a_write, std::span<const std::byte> a_bytes) {
			if constexpr (std::is_same_v<W, KeyWrite>)
				a_latest.Log(a_write);
			else
				a_latest.Log(a_write, a_bytes, version, noEnds, a_out);
		});
		a_latest.Settle(version, a_floor, a_tree.LastEntered(), [&](const void* a_key) { return a_tree.EnteredWith(a_key); }, a_out);
	}
}
