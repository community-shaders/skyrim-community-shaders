#pragma once

#include "Features/DrawcallLimitFix/Core/Gpu/SceneIndexReport.h"
#include "Features/DrawcallLimitFix/Core/Gpu/SceneRecords.h"

#include <array>
#include <chrono>
#include <deque>
#include <span>

namespace DCLF::ScenePublish
{
	inline constexpr std::uint32_t kNotFound = 0xFFFFFFFEu;

	/** @brief A watched geometry's properties: shader, alpha and the layer (LayerPropertyOf). */
	struct GeometryValues
	{
		const void* property = nullptr;
		const void* alpha = nullptr;
		const void* layer = nullptr;
		bool operator==(const GeometryValues&) const = default;
	};

	/**
	* @brief The scene family's index (ScenePublish.cpp): the records the events write, the watched geometries' structures, the watched
	* nodes, the placements, and the maps from a node or key to the objects an edit or a publish moves. It reads no engine memory: its
	* callers read the engine and hand it keys and values. An object's address is a key. The only engine objects it holds are the
	* references in its structures and bound nodes, and every operation that lets one go gives it to the caller.
	*
	* Any thread, and no operation assumes one. The locks are the members' own: structureLock, boundLock, leftLock and the shards'. No
	* operation takes a second one while it holds one, except leftLock or a shard's under structureLock or boundLock.
	*
	* A detach is two steps. NoteLeave is the detaching thread's: it numbers the detach and marks its root, whatever the subtree's size.
	* LeaveSlice takes the subtree out later, on any thread, from the index alone. Edits are ordered by their numbers (tickets), not by when
	* they arrive: a leave takes only what an edit numbered before it seeded, so an object attached again in between stays. An attach takes
	* its number before it reads the scene.
	* A subtree out of the world stays in the index as it left: edits inside it are not followed, and its next in-world attach seeds it again.
	*
	* Check and Compare are the diagnostics' (dclf.detach_check, tests/DrawcallLimitFixCPU/SceneIndexTests.cpp).
	*
	* Types names what the caller keeps in it:
	* - NodeValues, PropertyValues, AlphaValues: the records' values.
	* - GeometryRef, NodeRef: the references a structure and a bound node hold.
	* - PlacementEntry: a placement's state.
	* - GateKind, FormType, FormID.
	*/
	template <class Types>
	class SceneIndex
	{
	public:
		using GeometryRef = typename Types::GeometryRef;
		using NodeRef = typename Types::NodeRef;
		using FormType = typename Types::FormType;
		using FormID = typename Types::FormID;
		// The maps hold tens of thousands of entries. Segmented, a map that grows moves no values: an insert waits only for its buckets.
		template <class Value>
		using KeyedMap = ankerl::unordered_dense::segmented_map<const void*, Value>;
		using KeyMap = KeyedMap<MemberSet>;
		using ListMap = KeyedMap<std::vector<const void*>>;

		/** @brief A portal gate on a structure's chain (GateNode), by its place in the chain. */
		struct GateAt
		{
			std::uint16_t at = 0;  // its index in Structure::chain
			typename Types::GateKind kind{};
			std::uint8_t cullingMode = 0;
			bool shape = false;
			bool operator==(const GateAt&) const = default;
		};

		/** @brief A watched geometry's place in the scene: what its forward sort and the portal culls (GateFactsOf) need. */
		struct Structure
		{
			GeometryRef geometry{};                  // held: an edit's walk reads it
			const void* ordered = nullptr;           // the nearest BSOrderedNode above it
			std::uint32_t orderedIndex = kNotFound;  // its ordinal under `ordered`
			// The BSFadeNodes on its chain with its ordinal under each: its property's fade node sorts it when no ordered node does.
			std::vector<std::pair<const void*, std::uint32_t>> fadeNodes;
			std::vector<const void*> chain;   // its parents, nearest first
			std::vector<GateAt> gates;        // the rooms, portal shared nodes and multibound nodes in chain, nearest first
			std::vector<const void*> owners;  // the references on its chain, its own included, nearest first (keys)
			std::vector<std::uint16_t> ownersAt;  // by owner: how many of the chain's nodes it takes to reach it (0: the geometry's own)
			std::vector<std::pair<FormType, FormID>> ownerForms;  // by owner
			FormType ownerType{};             // the nearest reference's form type
			FormID ownerID{};                 // and its form ID
			bool mainOwned = false;           // its reference is the player or a projectile (written on the main thread)
			std::uint64_t ticket = 0;         // the newest edit that set `world`
			bool world = false;               // seeded at an in-world attach and not detached since: kept from a prune
			std::uint64_t kept = 0;
		};

		/** @brief What a composition reads of a structure: where the geometry sorts. A copy, so that it composes with no lock held. */
		struct SortPlace
		{
			bool held = false;  // the index has a structure
			const void* ordered = nullptr;
			std::uint32_t orderedIndex = kNotFound;
			std::vector<std::pair<const void*, std::uint32_t>> fadeNodes;
		};

		/** @brief A structure an edit made from its walk, outside the lock. */
		struct Walked
		{
			const void* geometry = nullptr;
			Structure structure;
		};

		using Ordinals = ankerl::unordered_dense::map<const void*, std::uint32_t>;  // geometry -> its ordinal under a sort node
		using SortNodes = std::vector<std::pair<const void*, Ordinals>>;
		/** @brief A sort node in an attached subtree, and the attach's geometries under it as a range of its list. */
		struct SortRange
		{
			const void* node = nullptr;
			std::uint32_t first = 0, last = 0;
		};

		/** @brief A watched node and the keys its writers publish it under. */
		struct BoundNode
		{
			NodeRef node{};  // held: a publish reads its bound
			std::vector<const void*> keys;
			std::vector<const void*> chain;  // its parents, nearest first
			const void* owner = nullptr;  // the nearest reference on its chain, its own included (a key)
			std::uint16_t ownerAt = 0;    // how many of the chain's nodes it takes to reach it (0: its own)
			FormType ownerType{};
			FormID ownerID{};
			std::uint64_t ticket = 0;  // the newest edit that set `world`
			std::uint64_t kept = 0;
			bool world = false;  // seeded at an in-world attach and not detached since: kept from a prune
		};

		/** @brief An object as it left the world: its nearest reference then, which still names its owner (an actor's parts after a reset). */
		struct LeftObject
		{
			std::uint64_t time = 0;  // the detach
			const void* owner = nullptr;
			FormType ownerType{};
			FormID ownerID{};
			std::uint64_t ticket = 0;  // the detach's number
			bool bound = false;        // it was a bound node
		};

		/** @brief The objects an in-world detach takes out, from a walk of the live graph (the check's and the tests'). */
		struct Leaving
		{
			const void* root = nullptr;
			std::vector<const void*> geometries, nodes;
			std::vector<std::pair<const void*, LeftObject>> left;  // both, with their owners
		};

		/** @brief A root that left the world. */
		struct LeftMark
		{
			std::uint64_t left = 0;  // its newest detach
			std::uint64_t back = 0;  // the newest in-world attach it came back with
		};

		/** @brief A detach whose subtree is still to be taken out. */
		struct PendingLeave
		{
			const void* root = nullptr;
			std::uint64_t ticket = 0;
			std::uint64_t time = 0;
			bool cut = false;  // the root stays drawn without its parent: its subtree stays the world's, and only its chains end at it
		};

		struct Placed : Types::PlacementEntry
		{
			std::uint64_t ticket = 0;  // the attach that seeded it
			bool listed = false;       // written since the lane took it last: its key is on the shard's list
		};

		struct PlacementShard
		{
			std::mutex lock;
			ankerl::unordered_dense::map<const void*, Placed> map;
			std::vector<const void*> dirty;
			std::uint64_t writes = 0;  // numbers the shard's writes, so that no two of one geometry have the same number
		};

		// The objects in-world detaches took out in the last kLeftKeptNs, until an in-world attach brings them back. Kept for a time, not a
		// count: a coc unloads the whole exterior at once (about 100 000 objects), and the plans still name some of them after the load.
		// Bounded, so an address the engine reuses long after is not taken for one that left.
		static constexpr std::uint64_t kLeftKeptNs = 60'000'000'000;
		static constexpr std::size_t kLeftMost = 1u << 20;

		/** @brief As Records' constructor. */
		SceneIndex(std::atomic<std::uint64_t>& a_order, void (*a_wake)()) :
			nodes(a_order, a_wake), properties(a_order, a_wake), alphas(a_order, a_wake), geometries(a_order, a_wake), dirtyKept(a_wake != nullptr) {}
		SceneIndex(const SceneIndex&) = delete;
		SceneIndex& operator=(const SceneIndex&) = delete;

		// ---- The records: the other half's inputs, written by the events on their threads ----

		Records<typename Types::NodeValues> nodes;
		Records<typename Types::PropertyValues> properties;
		Records<typename Types::AlphaValues> alphas;
		Records<GeometryValues> geometries;

		// ---- The structures, and the maps an edit finds the geometries it changes through. Edits take the lock unique; the seal shared ----

		std::shared_mutex structureLock;
		KeyedMap<Structure> structures;
		KeyMap under;          // node -> watched geometries with it on their chain. Sets: a cell's nodes are on thousands of chains.
		ListMap sorted;        // ordered or fade node -> geometries with an ordinal under it
		// Move key -> watched geometries it names (PlacementKeysOf), for the placements a writer's publish takes again. A geometry's own key
		// is not in it: that one's geometry is in `structures`.
		KeyMap placementKeys;
		std::uint64_t newestLinked = 0;  // the highest number of an attach that linked a structure
		std::vector<const void*> structureDirty;
		KeySet structuresDeparted;  // the structures that are not the world's: what a prune looks at

		// ---- The bound keys: the watched nodes each writer's publish key moves ----

		std::shared_mutex boundLock;
		ListMap boundKeys;  // a writer's key -> the watched nodes it moves, and the lights (their address with the low bit set)
		KeyedMap<BoundNode> boundNodes;
		KeyMap boundUnder;     // node -> bound nodes with it on their chain
		KeySet boundDeparted;  // the bound nodes that are not the world's

		// ---- Placements: the in-world geometries' transform halves, taken in write hooks ----

		std::array<PlacementShard, 32> placements;
		PlacementShard& PlacementShardOf(const void* a_geometry) { return placements[(reinterpret_cast<std::uintptr_t>(a_geometry) >> 5) % placements.size()]; }
		/** @brief a_geometry's placement in a_shard, whose lock is held, was written. */
		void MarkPlacement(PlacementShard& a_shard, const void* a_geometry, Placed& a_placed)
		{
			if (!dirtyKept)
				return;
			if (!std::exchange(a_placed.listed, true))
				a_shard.dirty.push_back(a_geometry);
			placementsMarked.fetch_or(1u << static_cast<std::uint32_t>(&a_shard - placements.data()), std::memory_order_acq_rel);
		}
		/** @brief As Records::TakeWritten, for the placements. */
		template <class Take>
		void TakeWrittenPlacements(Take&& a_take)
		{
			for (std::uint32_t bits = placementsMarked.exchange(0, std::memory_order_acq_rel); bits; bits &= bits - 1) {
				auto& shard = placements[std::countr_zero(bits)];
				const std::scoped_lock lock(shard.lock);
				for (const void* key : shard.dirty)
					if (const auto it = shard.map.find(key); it == shard.map.end())
						a_take(key, static_cast<const typename Types::PlacementEntry*>(nullptr));
					else if (std::exchange(it->second.listed, false))
						a_take(key, static_cast<const typename Types::PlacementEntry*>(&it->second));
				shard.dirty.clear();
			}
		}
		/** @brief a_geometry's placement goes, unless an attach after a_ticket seeded it. */
		void DropPlacement(const void* a_geometry, std::uint64_t a_ticket)
		{
			auto& shard = PlacementShardOf(a_geometry);
			const std::scoped_lock lock(shard.lock);
			if (const auto it = shard.map.find(a_geometry); it != shard.map.end() && it->second.ticket <= a_ticket) {
				it->second.listed = false;
				MarkPlacement(shard, a_geometry, it->second);
				shard.map.erase(it);
			}
		}
		/**
		* @brief Whether the attach numbered a_ticket still has a_geometry in the world and may take its placement. With structureLock held
		* until the placement is in: a leave that came after the link finds it there, or keeps it from coming.
		*/
		bool SeedsPlacement(const void* a_geometry, std::uint64_t a_ticket) const
		{
			const auto it = structures.find(a_geometry);
			return it != structures.end() && Seeds(it->second, a_ticket);
		}
		static bool Seeds(const Structure& a_structure, std::uint64_t a_ticket) { return a_structure.world && a_structure.ticket == a_ticket; }

		// ---- Objects that left the world: a kept item the sampling job's plans still name for a few frames after its detach ----

		std::mutex leftLock;
		ankerl::unordered_dense::map<const void*, LeftObject> left;
		std::deque<std::pair<std::uint64_t, const void*>> leftOrder;  // (detach time, object), oldest first

		ankerl::unordered_dense::map<const void*, LeftMark> marks;  // the roots of the detaches below
		std::atomic<std::uint32_t> markCount{ 0 };                  // marks' size, read without the lock
		std::deque<PendingLeave> pendingLeaves;                     // not begun, oldest first
		std::deque<PendingLeave> settlingLeaves;                    // done once, while an older attach was at work: done again after it
		std::atomic<std::uint32_t> leaves{ 0 };                     // both, and the ones under way

		/** @brief a_objects left by the detach numbered a_ticket, at a_now. */
		void NoteLeft(const std::vector<std::pair<const void*, LeftObject>>& a_objects, std::uint64_t a_now, std::uint64_t a_ticket)
		{
			const std::scoped_lock lock(leftLock);
			for (auto [object, entry] : a_objects) {
				entry.time = a_now;
				entry.ticket = a_ticket;
				auto [it, added] = left.try_emplace(object, entry);
				if (!added) {
					// Noted by this leave already, or by a newer one: a leave done again comes after newer ones.
					if (it->second.ticket >= a_ticket) {
						it->second.bound |= entry.bound;
						continue;
					}
					entry.bound |= it->second.bound;
					it->second = entry;
				}
				leftOrder.emplace_back(a_now, object);
			}
			// An entry whose object came back, or left again later, no longer names its marker.
			while (!leftOrder.empty() && (leftOrder.size() > kLeftMost || (a_now > leftOrder.front().first && a_now - leftOrder.front().first > kLeftKeptNs))) {
				const auto [time, object] = leftOrder.front();
				if (const auto it = left.find(object); it != left.end() && it->second.time == time)
					left.erase(it);
				leftOrder.pop_front();
			}
		}

		/** @brief The in-world attach numbered a_ticket brings a_objects: what is attached under them is in the world again (AnyAway). At its start. */
		void NoteReturning(std::span<const void* const> a_objects, std::uint64_t a_ticket)
		{
			const std::scoped_lock lock(leftLock);
			if (marks.empty())
				return;
			for (const void* object : a_objects)
				if (const auto it = marks.find(object); it != marks.end())
					it->second.back = (std::max)(it->second.back, a_ticket);
		}

		/**
		* @brief The in-world attach numbered a_ticket has brought a_objects. At its end, with their structures, bound nodes and placements in: a
		* reader finds one of those or that the object left, never neither.
		*/
		void NoteBack(std::span<const void* const> a_objects, std::uint64_t a_ticket)
		{
			const std::scoped_lock lock(leftLock);
			// A leave can be done before an attach older than its detach gets here.
			for (const void* object : a_objects)
				if (const auto it = left.find(object); it != left.end() && it->second.ticket < a_ticket)
					left.erase(it);
		}

		/**
		* @brief An in-world detach of a_root, on its thread before the engine's, whatever the subtree's size: the subtree is no longer the
		* world's from now (Away), and goes at a LeaveSlice. a_number() gives the detach's number. It is taken under the lock that shows the
		* mark, so an attach numbered later sees the mark. a_cut: see PendingLeave::cut. Returns the number.
		*/
		template <class Number>
		std::uint64_t NoteLeave(const void* a_root, std::uint64_t a_now, bool a_cut, Number&& a_number)
		{
			const std::scoped_lock lock(leftLock);
			const std::uint64_t ticket = a_number();
			if (!a_cut) {
				marks[a_root].left = ticket;
				markCount.store(static_cast<std::uint32_t>(marks.size()), std::memory_order_release);
			}
			pendingLeaves.push_back({ a_root, ticket, a_now, a_cut });
			leaves.fetch_add(1, std::memory_order_acq_rel);
			return ticket;
		}

		/** @brief Whether a_held, a_object's structure or bound node, left the world by a detach whose leave has not taken it yet. Its lock held. */
		template <class Held>
		bool Away(const void* a_object, const Held& a_held)
		{
			if (!markCount.load(std::memory_order_acquire))
				return false;
			const std::scoped_lock lock(leftLock);
			const auto away = [&](const void* a_key) {
				const auto it = marks.find(a_key);
				return it != marks.end() && it->second.left > a_held.ticket;
			};
			return away(a_object) || std::ranges::any_of(a_held.chain, away);
		}

		/** @brief Whether one of a_ancestors left the world and has not come back: what is attached under it is not in the world. */
		bool AnyAway(std::span<const void* const> a_ancestors)
		{
			const std::scoped_lock lock(leftLock);
			return std::ranges::any_of(a_ancestors, [&](const void* a_key) {
				const auto it = marks.find(a_key);
				return it != marks.end() && it->second.left > it->second.back;
			});
		}

		/** @brief Whether a_geometry is the world's now. a_ticket takes the edit that brought it. */
		bool InWorld(const void* a_geometry, std::uint64_t* a_ticket = nullptr)
		{
			const std::shared_lock lock(structureLock);
			const auto it = structures.find(a_geometry);
			if (it == structures.end() || !it->second.world || Away(a_geometry, it->second))
				return false;
			if (a_ticket)
				*a_ticket = it->second.ticket;
			return true;
		}

		/**
		* @brief a_use(i, SortPlace) for each i of [a_begin, a_end), of the geometry a_geometry(i). Both run with no lock held: an attach waits
		* for structureLock on the engine's thread, so it is held for one slice's copies at a time.
		* An edit between two slices changes the later ones only. It marks every geometry it changes in structureDirty before it lets the lock
		* go, so a caller that drained the list before this reads the earlier ones again after its next drain.
		*/
		template <class GeometryOf, class Use>
		void ForSortPlaces(std::size_t a_begin, std::size_t a_end, GeometryOf&& a_geometry, Use&& a_use)
		{
			thread_local std::array<SortPlace, kSortSlice> t_places;
			std::array<const void*, kSortSlice> keys;
			for (std::size_t at = a_begin; at < a_end; at += kSortSlice) {
				const std::size_t count = (std::min)(kSortSlice, a_end - at);
				for (std::size_t i = 0; i < count; ++i)
					keys[i] = a_geometry(at + i);
				{
					const std::shared_lock lock(structureLock);
					for (std::size_t i = 0; i < count; ++i) {
						const auto it = structures.find(keys[i]);
						auto& place = t_places[i];
						place.held = it != structures.end();
						if (!place.held)
							continue;
						place.ordered = it->second.ordered;
						place.orderedIndex = it->second.orderedIndex;
						place.fadeNodes.assign(it->second.fadeNodes.begin(), it->second.fadeNodes.end());
					}
				}
				for (std::size_t i = 0; i < count; ++i)
					a_use(at + i, std::as_const(t_places[i]));
			}
		}
		static constexpr std::size_t kSortSlice = 16;

		/** @brief Whether a_root, or the first geometry listed under it, is the world's. Constant time. */
		bool HoldsWorld(const void* a_root)
		{
			const std::shared_lock lock(structureLock);
			const auto world = [&](const void* a_geometry) {
				const auto it = structures.find(a_geometry);
				return it != structures.end() && it->second.world && !Away(a_geometry, it->second);
			};
			if (world(a_root))
				return true;
			const auto it = under.find(a_root);
			return it != under.end() && world(*it->second.begin());
		}

		/** @brief The time of the oldest detach still to be finished, 0 for none. */
		std::uint64_t OldestLeave()
		{
			const std::scoped_lock lock(leftLock);
			if (!settlingLeaves.empty())
				return settlingLeaves.front().time;
			return pendingLeaves.empty() ? 0 : pendingLeaves.front().time;
		}

		bool Left(const void* a_object, LeftObject* a_out = nullptr)
		{
			const std::scoped_lock lock(leftLock);
			const auto it = left.find(a_object);
			if (it == left.end())
				return false;
			if (a_out)
				*a_out = it->second;
			return true;
		}

		// ---- Links ----

		/** @brief The move keys a structure is listed under in `placementKeys`: its references (or every node above it when it has none) and its ordered node. */
		static void PlacementKeysOf(const Structure& a_structure, std::vector<const void*>& a_out)
		{
			a_out.clear();
			a_out.insert(a_out.end(), a_structure.owners.begin(), a_structure.owners.end());
			if (a_structure.owners.empty())
				a_out.insert(a_out.end(), a_structure.chain.begin(), a_structure.chain.end());
			if (a_structure.ordered)
				a_out.push_back(a_structure.ordered);
			SortUnique(a_out);
		}

		/** @brief The move keys a structure's writers publish under, sorted: those and the geometry. */
		static void StructureKeys(const void* a_geometry, const Structure& a_structure, std::vector<const void*>& a_out)
		{
			PlacementKeysOf(a_structure, a_out);
			a_out.insert(std::ranges::lower_bound(a_out, a_geometry), a_geometry);
		}

		/** @brief The sort nodes a structure is linked under in `sorted`: its ordered node and its fade nodes, sorted and unique. */
		static void SortNodesOf(const Structure& a_structure, std::vector<const void*>& a_out)
		{
			a_out.clear();
			if (a_structure.ordered)
				a_out.push_back(a_structure.ordered);
			for (const auto& [node, index] : a_structure.fadeNodes)
				a_out.push_back(node);
			SortUnique(a_out);
		}

		/** @brief a_member out of a_map[a_key], and the entry with its last member. The map's lock held unique. */
		template <class Map>
		static void Unlink(Map& a_map, const void* a_key, const void* a_member)
		{
			if (const auto it = a_map.find(a_key); it != a_map.end()) {
				if constexpr (requires { it->second.contains(a_member); })
					it->second.erase(a_member);
				else
					std::erase(it->second, a_member);
				if (it->second.empty())
					a_map.erase(it);
			}
		}

		/** @brief structureLock held unique, as for the next three. */
		void LinkStructure(const void* a_geometry, const Structure& a_structure)
		{
			thread_local std::vector<const void*> t_keys;
			PlacementKeysOf(a_structure, t_keys);
			for (const void* key : t_keys)
				placementKeys[key].insert(a_geometry);
			for (const void* node : a_structure.chain)
				under[node].insert(a_geometry);
			SortNodesOf(a_structure, t_keys);
			for (const void* node : t_keys)
				sorted[node].push_back(a_geometry);
		}

		void UnlinkStructure(const void* a_geometry, const Structure& a_structure)
		{
			thread_local std::vector<const void*> t_keys;
			PlacementKeysOf(a_structure, t_keys);
			for (const void* key : t_keys)
				Unlink(placementKeys, key, a_geometry);
			for (const void* node : a_structure.chain)
				Unlink(under, node, a_geometry);
			SortNodesOf(a_structure, t_keys);
			for (const void* node : t_keys)
				Unlink(sorted, node, a_geometry);
		}

		/**
		* @brief Moves a_geometry's links from a_old to a_new, with the same result as UnlinkStructure(a_old) then LinkStructure(a_new).
		* Only the nodes and keys that differ change: an edit mostly keeps the chain below the edited node.
		*/
		void RelinkStructure(const void* a_geometry, const Structure& a_old, const Structure& a_new)
		{
			thread_local std::vector<const void*> t_old, t_new;
			PlacementKeysOf(a_old, t_old);
			PlacementKeysOf(a_new, t_new);
			ForDifference(
				t_old, t_new, [&](const void* a_key) { Unlink(placementKeys, a_key, a_geometry); }, [&](const void* a_key) { placementKeys[a_key].insert(a_geometry); });
			t_old.assign(a_old.chain.begin(), a_old.chain.end());
			t_new.assign(a_new.chain.begin(), a_new.chain.end());
			std::ranges::sort(t_old);
			std::ranges::sort(t_new);
			ForDifference(
				t_old, t_new, [&](const void* a_node) { Unlink(under, a_node, a_geometry); }, [&](const void* a_node) { under[a_node].insert(a_geometry); });
			SortNodesOf(a_old, t_old);
			SortNodesOf(a_new, t_new);
			ForDifference(
				t_old, t_new, [&](const void* a_node) { Unlink(sorted, a_node, a_geometry); }, [&](const void* a_node) { sorted[a_node].push_back(a_geometry); });
		}

		/** @brief a_ordinals (those under a_node) into the structures of the geometries sorted under a_node. */
		void ApplyOrdinals(const void* a_node, const Ordinals& a_ordinals)
		{
			const auto at = sorted.find(a_node);
			if (at == sorted.end())
				return;
			for (const void* geometry : at->second) {
				const auto it = structures.find(geometry);
				if (it == structures.end())
					continue;
				auto& structure = it->second;
				// One that is no longer under the node has left: it keeps the row it left with.
				const auto ordinal = a_ordinals.find(geometry);
				if (ordinal == a_ordinals.end())
					continue;
				const std::uint32_t index = ordinal->second;
				if (structure.ordered == a_node)
					structure.orderedIndex = index;
				for (auto& [fade, fadeIndex] : structure.fadeNodes)
					if (fade == a_node)
						fadeIndex = index;
				MarkStructure(geometry);
			}
		}

		/** @brief a_key's world mark as a_world into a_departed, under the lock of the map the key is in. */
		static void NoteWorld(KeySet& a_departed, const void* a_key, bool a_world)
		{
			if (a_world)
				a_departed.erase(a_key);
			else
				a_departed.insert(a_key);
		}

		// ---- Operations. They take the locks they need ----

		/**
		* @brief Links a_walked (made outside the lock: the seal's compose waits only for the link) in place of the structures they replace,
		* their kept version and world mark carried, and applies the ordinals under the sort nodes. A structure a newer edit decided stays.
		* A walked structure with no ticket is an edit that decides no mark.
		*/
		void LinkWalked(std::vector<Walked>& a_walked, const SortNodes& a_ordinals)
		{
			LinkWalked(a_walked, a_ordinals, {}, 0, nullptr);
		}
		/**
		* @brief As above, for the attach numbered a_ticket whose structures hold their ordinals under a_ranges already. a_behind takes the
		* nodes of those that a newer edit has geometries under: the ordinals there are to be read again.
		*/
		void LinkWalked(std::vector<Walked>& a_walked, const SortNodes& a_ordinals, std::span<const SortRange> a_ranges, std::uint64_t a_ticket,
			std::vector<const void*>* a_behind)
		{
			const std::unique_lock lock(structureLock);
			for (auto& walked : a_walked) {
				newestLinked = (std::max)(newestLinked, walked.structure.ticket);
				auto [it, added] = structures.try_emplace(walked.geometry);
				if (added)
					LinkStructure(walked.geometry, walked.structure);
				else {
					if (walked.structure.ticket && it->second.ticket > walked.structure.ticket)
						continue;
					RelinkStructure(walked.geometry, it->second, walked.structure);
					walked.structure.kept = it->second.kept;
					walked.structure.ticket = (std::max)(it->second.ticket, walked.structure.ticket);
					walked.structure.world |= it->second.world;
				}
				it->second = std::move(walked.structure);
				NoteWorld(structuresDeparted, walked.geometry, it->second.world);
				MarkStructure(walked.geometry);
			}
			for (const auto& [node, ordinals] : a_ordinals)
				ApplyOrdinals(node, ordinals);
			if (newestLinked <= a_ticket)
				return;
			for (const auto& range : a_ranges)
				if (const auto it = sorted.find(range.node); it != sorted.end() && std::ranges::any_of(it->second, [&](const void* a_geometry) {
						const auto held = structures.find(a_geometry);
						return held != structures.end() && held->second.ticket > a_ticket;
					}))
					a_behind->push_back(range.node);
		}

		/**
		* @brief The nodes among a_objects that an attach binds again, whether a geometry is under them or not: those still bound, since a list
		* may have kept a root in the world without its parent, and those that left, since a list may still name them.
		*/
		std::vector<const void*> BoundBefore(std::span<const void* const> a_objects)
		{
			std::vector<const void*> out, others;
			{
				const std::shared_lock lock(boundLock);
				for (const void* object : a_objects)
					(boundNodes.contains(object) ? out : others).push_back(object);
			}
			// After the bound nodes: a leave notes a node as left before it lets go of boundLock.
			const std::scoped_lock lock(leftLock);
			if (!left.empty())
				for (const void* object : others)
					if (const auto it = left.find(object); it != left.end() && it->second.bound)
						out.push_back(object);
			return out;
		}

		/** @brief Whether the in-world attach numbered a_ticket, or a newer edit, decided the bound node a_node. */
		bool BoundSince(const void* a_node, std::uint64_t a_ticket)
		{
			const std::shared_lock lock(boundLock);
			const auto it = boundNodes.find(a_node);
			return it != boundNodes.end() && it->second.ticket >= a_ticket;
		}

		/**
		* @brief Watches a_node with a_bound's keys, chain and owner, read now. One held already takes them when a_bound is an in-world
		* attach's, unless a newer edit decided it.
		*/
		void Bind(const void* a_node, BoundNode&& a_bound)
		{
			const std::unique_lock lock(boundLock);
			auto [it, fresh] = boundNodes.try_emplace(a_node);
			auto& bound = it->second;
			if (!fresh && (!a_bound.world || bound.ticket > a_bound.ticket))
				return;
			if (fresh)
				bound.node = std::move(a_bound.node);
			Rekey(a_node, bound, std::move(a_bound.keys));
			if (bound.chain != a_bound.chain) {
				for (const void* node : bound.chain)
					Unlink(boundUnder, node, a_node);
				bound.chain = std::move(a_bound.chain);
				for (const void* node : bound.chain)
					boundUnder[node].insert(a_node);
			}
			bound.owner = a_bound.owner;
			bound.ownerAt = a_bound.ownerAt;
			bound.ownerType = a_bound.ownerType;
			bound.ownerID = a_bound.ownerID;
			bound.ticket = a_bound.ticket;
			bound.world = a_bound.world;
			NoteWorld(boundDeparted, a_node, bound.world);
		}

		/** @brief a_bound's writers' keys become a_keys. boundLock held unique. */
		void Rekey(const void* a_node, BoundNode& a_bound, std::vector<const void*>&& a_keys)
		{
			if (a_bound.keys == a_keys)
				return;
			for (const void* key : a_bound.keys)
				Unlink(boundKeys, key, a_node);
			a_bound.keys = std::move(a_keys);
			for (const void* key : a_bound.keys)
				boundKeys[key].push_back(a_node);
		}

		/** @brief a_node was watched for a geometry that left the world meanwhile: not the world's, unless an edit after a_ticket decided it. */
		void Unbind(const void* a_node, std::uint64_t a_ticket)
		{
			nodes.Exit(a_node, a_ticket);
			const std::unique_lock lock(boundLock);
			if (const auto it = boundNodes.find(a_node); it != boundNodes.end() && it->second.ticket <= a_ticket) {
				it->second.world = false;
				boundDeparted.insert(a_node);
			}
		}

		/** @brief What leaves did. */
		struct LeaveWork
		{
			std::uint64_t leaves = 0;  // finished
			std::uint64_t geometries = 0, nodes = 0;
			std::uint64_t newer = 0;      // objects listed under a root that a newer edit had brought back
			std::uint64_t again = 0;      // leaves done again after an older attach ended
			std::uint64_t late = 0;       // geometries only that second time found
			std::uint64_t heldMaxNs = 0;  // the longest hold of structureLock or boundLock
		};

		/** @brief A leave under way, its caller's. */
		class LeaveRun
		{
			friend SceneIndex;
			PendingLeave leave;
			bool active = false;
			bool settled = false;  // no older attach was at work when it began
			bool again = false;
			bool bound = false;  // past the structures
			bool begun = false;  // the phase's first slice ran
			std::size_t at = 0;
			std::vector<const void*> slice;
			KeySet noted;                                          // the nodes noted as left
			std::vector<std::pair<const void*, LeftObject>> left;  // a slice's
		};
		enum class LeaveState : std::uint8_t
		{
			Idle,     // no leave is left
			Waiting,  // those left are too young, or wait for an older attach
			More
		};
		static constexpr std::size_t kLeaveSlice = 64;

		/**
		* @brief a_leaving, listed from the live graph, stops being the world's at once, by a detach numbered a_ticket. What no kept set
		* watched goes now; the rest goes at a prune once no kept set reads it. The caller ends the chains of the structures that stay. a_release
		* takes each engine reference let go, with no lock held.
		*/
		template <class Release>
		void Leave(const Leaving& a_leaving, std::uint64_t a_ticket, std::uint64_t a_now, Release&& a_release)
		{
			NoteLeft(a_leaving.left, a_now, a_ticket);
			LeaveWork work;
			Released released;
			{
				const std::unique_lock lock(structureLock);
				for (const void* geometry : a_leaving.geometries)
					TakeStructure(geometry, a_ticket, nullptr, released, work);
			}
			for (const void* geometry : a_leaving.geometries)
				TakeRecords(geometry, a_ticket);
			std::vector<const void*> bound = a_leaving.nodes;
			bound.insert(bound.end(), a_leaving.geometries.begin(), a_leaving.geometries.end());
			TakeBound(bound, a_ticket, a_leaving.root, a_now, released, work);
			released.Give(a_release);
		}

		/**
		* @brief The next kLeaveSlice objects of a_run's leave, or of the oldest one when it has none. Any thread, with an a_run of its own.
		*
		* a_floor() gives a number: every attach numbered below it has ended. A leave that begins before all its older attaches have ended
		* is done all the same, and done again after them, so a slow attach holds back nothing but that second time.
		* Leaves noted after a_before are left for later. a_release as Leave's.
		*/
		template <class Floor, class Release>
		LeaveState LeaveSlice(LeaveRun& a_run, Floor&& a_floor, std::uint64_t a_before, Release&& a_release, LeaveWork& a_work)
		{
			if (!a_run.active) {
				if (!leaves.load(std::memory_order_acquire))
					return LeaveState::Idle;
				const std::uint64_t floor = a_floor();
				const std::scoped_lock lock(leftLock);
				a_run.again = !settlingLeaves.empty() && floor > settlingLeaves.front().ticket;
				if (!a_run.again && (pendingLeaves.empty() || pendingLeaves.front().time > a_before))
					return pendingLeaves.empty() && settlingLeaves.empty() ? LeaveState::Idle : LeaveState::Waiting;
				auto& from = a_run.again ? settlingLeaves : pendingLeaves;
				a_run.leave = from.front();
				from.pop_front();
				a_run.active = true;
				a_run.settled = floor > a_run.leave.ticket;
				a_run.bound = a_run.begun = false;
				a_run.noted.clear();
			}
			const auto& leave = a_run.leave;
			Released released;
			bool more = false;
			if (!a_run.bound) {
				const auto before = a_work.geometries;
				{
					const std::unique_lock lock(structureLock);
					const Hold hold(a_work);
					more = NextSlice(a_run, under, structures);
					if (leave.cut) {
						for (const void* geometry : a_run.slice)
							if (const auto it = structures.find(geometry); it != structures.end() && it->second.world && it->second.ticket < leave.ticket)
								CutStructure(geometry, it->second, leave.root);
						a_run.slice.clear();
					} else {
						a_run.left.clear();
						std::erase_if(a_run.slice, [&](const void* a_geometry) { return !TakeStructure(a_geometry, leave.ticket, &a_run, released, a_work); });
						// Before the lock goes: a reader finds an object's structure or that it left, never neither.
						if (!a_run.left.empty())
							NoteLeft(a_run.left, leave.time, leave.ticket);
					}
				}
				for (const void* geometry : a_run.slice)
					TakeRecords(geometry, leave.ticket);
				if (a_run.again)
					a_work.late += a_work.geometries - before;
				if (!more) {
					a_run.bound = true;
					a_run.begun = false;
					more = true;
				}
			} else {
				{
					const std::shared_lock lock(boundLock);
					more = NextSlice(a_run, boundUnder, boundNodes);
				}
				if (leave.cut) {
					const std::unique_lock lock(boundLock);
					for (const void* node : a_run.slice)
						if (const auto it = boundNodes.find(node); it != boundNodes.end() && it->second.world && it->second.ticket < leave.ticket)
							CutBound(node, it->second, leave.root);
				} else
					TakeBound(a_run.slice, leave.ticket, leave.root, leave.time, released, a_work);
			}
			released.Give(a_release);
			if (!more) {
				a_run.active = false;
				a_work.again += a_run.again;
				const std::scoped_lock lock(leftLock);
				if (a_run.settled) {
					if (const auto it = marks.find(leave.root); it != marks.end() && it->second.left == leave.ticket) {
						marks.erase(it);
						markCount.store(static_cast<std::uint32_t>(marks.size()), std::memory_order_release);
					}
					++a_work.leaves;
					leaves.fetch_sub(1, std::memory_order_acq_rel);
				} else
					settlingLeaves.push_back(leave);
			}
			return LeaveState::More;
		}

		/**
		* @brief a_root leaves its parent and stays the world's: the structures and bound nodes under it end their chains at it. Ordinals stay as they are, since only
		* their order is read and taking geometries away keeps the order of the rest. Returns how many structures it changed.
		*/
		std::size_t Cut(const void* a_root)
		{
			std::size_t cut = 0;
			{
				const std::unique_lock lock(structureLock);
				if (const auto it = structures.find(a_root); it != structures.end() && it->second.world)
					cut += CutStructure(a_root, it->second, a_root);
				if (const auto it = under.find(a_root); it != under.end()) {
					// Copied: an unlink can move the map's entries.
					const std::vector<const void*> members(it->second.begin(), it->second.end());
					for (const void* geometry : members)
						if (auto& structure = structures.find(geometry)->second; structure.world)
							cut += CutStructure(geometry, structure, a_root);
				}
			}
			CutBoundUnder(a_root);
			return cut;
		}

		/** @brief Cut's, for the bound nodes alone. */
		void CutBoundUnder(const void* a_root)
		{
			const std::unique_lock lock(boundLock);
			if (const auto it = boundNodes.find(a_root); it != boundNodes.end() && it->second.world)
				CutBound(a_root, it->second, a_root);
			if (const auto it = boundUnder.find(a_root); it != boundUnder.end()) {
				const std::vector<const void*> members(it->second.begin(), it->second.end());
				for (const void* node : members)
					if (auto& bound = boundNodes.find(node)->second; bound.world)
						CutBound(node, bound, a_root);
			}
		}

		/** @brief A prune under way: what had left the world at its start. Run in slices, so no lock is held for more than one. */
		class Pruning
		{
			friend SceneIndex;
			enum Kind : std::size_t
			{
				kStructures,  // before the nodes, which stay while a structure sorts under them
				kBoundNodes,
				kNodes,
				kProperties,
				kAlphas,
				kGeometries,
				kKinds
			};
			std::uint64_t version = 0;  // what no kept set from it on watches may go
			std::array<std::vector<const void*>, kKinds> keys;
			std::size_t kind = 0, at = 0;
			std::vector<const void*> slice;
		};
		static constexpr std::size_t kPruneSlice = 64;

		/** @brief Starts a prune of what no kept set from a_version on watches. */
		void StartPrune(Pruning& a_pruning, std::uint64_t a_version)
		{
			a_pruning = {};
			a_pruning.version = a_version;
			{
				const std::shared_lock lock(structureLock);
				a_pruning.keys[Pruning::kStructures].assign(structuresDeparted.begin(), structuresDeparted.end());
			}
			{
				const std::shared_lock lock(boundLock);
				a_pruning.keys[Pruning::kBoundNodes].assign(boundDeparted.begin(), boundDeparted.end());
			}
			nodes.Departed(a_pruning.keys[Pruning::kNodes]);
			properties.Departed(a_pruning.keys[Pruning::kProperties]);
			alphas.Departed(a_pruning.keys[Pruning::kAlphas]);
			geometries.Departed(a_pruning.keys[Pruning::kGeometries]);
		}

		/**
		* @brief The next kPruneSlice objects of a_pruning: those still not the world's go, unless a kept set reads them or a structure
		* sorts under them (nodes). a_unread(keys) takes the keys the installed kept set reads out of its list; a_release as Leave's. Both
		* are called with no lock held. a_dropped counts what went. False when the prune is done.
		*/
		template <class Unread, class Release>
		bool PruneSlice(Pruning& a_pruning, Unread&& a_unread, Release&& a_release, std::size_t& a_dropped)
		{
			while (a_pruning.kind < Pruning::kKinds && a_pruning.at >= a_pruning.keys[a_pruning.kind].size()) {
				++a_pruning.kind;
				a_pruning.at = 0;
			}
			if (a_pruning.kind == Pruning::kKinds)
				return false;
			const auto& keys = a_pruning.keys[a_pruning.kind];
			const std::size_t end = (std::min)(keys.size(), a_pruning.at + kPruneSlice);
			auto& slice = a_pruning.slice;
			slice.assign(keys.begin() + static_cast<std::ptrdiff_t>(a_pruning.at), keys.begin() + static_cast<std::ptrdiff_t>(end));
			a_pruning.at = end;
			a_unread(slice);
			if (a_pruning.kind == Pruning::kBoundNodes || a_pruning.kind == Pruning::kNodes) {
				const std::shared_lock lock(structureLock);
				std::erase_if(slice, [&](const void* a_node) { return sorted.contains(a_node); });
			}
			Released released;
			const auto gone = [&](const auto& a_entry) { return a_entry.kept < a_pruning.version && !a_entry.world; };
			switch (a_pruning.kind) {
			case Pruning::kStructures:
				{
					const std::unique_lock lock(structureLock);
					for (const void* geometry : slice)
						if (const auto it = structures.find(geometry); it != structures.end() && gone(it->second)) {
							DropPlacement(geometry, it->second.ticket);
							EraseStructure(it, released);
							++a_dropped;
						}
				}
				break;
			case Pruning::kBoundNodes:
				{
					const std::unique_lock lock(boundLock);
					for (const void* node : slice)
						if (const auto it = boundNodes.find(node); it != boundNodes.end() && gone(it->second)) {
							EraseBoundNode(it, released);
							++a_dropped;
						}
				}
				break;
			case Pruning::kNodes:
				a_dropped += DropOlder(nodes, a_pruning);
				break;
			case Pruning::kProperties:
				a_dropped += DropOlder(properties, a_pruning);
				break;
			case Pruning::kAlphas:
				a_dropped += DropOlder(alphas, a_pruning);
				break;
			case Pruning::kGeometries:
				a_dropped += DropOlder(geometries, a_pruning);
				break;
			}
			released.Give(a_release);
			return true;
		}

		// ---- The checks ----

		/**
		* @brief The index against itself: every map made again from the structures and the bound nodes alone, and the user counts from the
		* in-world geometries' records. No operation may run beside it.
		*/
		void Check(IndexReport& a_report)
		{
			std::atomic<std::uint64_t> order{ 0 };
			SceneIndex again(order, nullptr);
			{
				const std::shared_lock lock(structureLock);
				for (const auto& [geometry, structure] : structures) {
					again.LinkStructure(geometry, structure);
					if (structure.world && !geometries.IsWorld(geometry))
						a_report.Add("links: world structure with no world record", geometry);
				}
				a_report.checked += structures.size();
				a_report.Members("links: under", under, again.under);
				a_report.Members("links: placement keys", placementKeys, again.placementKeys);
				a_report.Members("links: sorted", sorted, again.sorted);
			}
			{
				const std::shared_lock lock(boundLock);
				for (const auto& [node, bound] : boundNodes) {
					for (const void* key : bound.keys)
						again.boundKeys[key].push_back(node);
					for (const void* above : bound.chain)
						again.boundUnder[above].insert(node);
				}
				a_report.checked += boundNodes.size();
				a_report.Members("links: bound keys", boundKeys, again.boundKeys);
				a_report.Members("links: bound under", boundUnder, again.boundUnder);
			}
			ankerl::unordered_dense::map<const void*, std::uint32_t> propertyUsers, alphaUsers;
			for (const auto& [geometry, record] : geometries.Copy())
				if (record.world && record.seq) {
					for (const void* key : { record.values.property, record.values.layer })
						if (key)
							++propertyUsers[key];
					if (record.values.alpha)
						++alphaUsers[record.values.alpha];
				}
			{
				const std::shared_lock lock(structureLock);
				a_report.Departed("departed: structure", structures, structuresDeparted);
			}
			{
				const std::shared_lock lock(boundLock);
				a_report.Departed("departed: bound node", boundNodes, boundDeparted);
			}
			nodes.CheckDeparted(a_report, "departed: node record");
			properties.CheckDeparted(a_report, "departed: property record");
			alphas.CheckDeparted(a_report, "departed: alpha record");
			geometries.CheckDeparted(a_report, "departed: geometry record");
			a_report.Users("users: property", properties.Copy(), propertyUsers);
			a_report.Users("users: alpha", alphas.Copy(), alphaUsers);
		}

		/**
		* @brief This index against a_other, which another handler fed with the same edits: the structures with their chains, the maps, the
		* records' keys with their marks and user counts, the placements' and left objects' keys. Ordinals are compared by the order they
		* give each sort node's in-world geometries. No operation may run beside it on either.
		* The engine can clear a node's reference after its subtree left the world. A handler that walks the live graph at a later detach
		* outside it then loses the reference, where a cut keeps the one the geometry left with. So such a structure's references and
		* placement keys are only counted (leftOwners): writers publish for the world's alone.
		* An object whose reference was cleared while it was still the world's counts with them.
		* Left objects are compared by the answer a reader gets: an entry for an object the index holds is never read. A late leave also notes
		* the nodes between a part that stayed out and a root that came back, which with nothing left under them are the world's but unknown.
		*/
		void Compare(SceneIndex& a_other, IndexReport& a_report)
		{
			{
				const std::shared_lock lock(structureLock), otherLock(a_other.structureLock);
				KeySet leftOwners;
				a_report.Both("structure", structures, a_other.structures, [&](const void* a_key, const Structure& a_a, const Structure& a_b) {
					const auto differs = [&](const char* a_what, bool a_differs) {
						if (a_differs)
							a_report.Add(std::string("structure: ") + a_what, a_key);
					};
					const auto node = [](const auto& a_fade) { return a_fade.first; };
					differs("chain", a_a.chain != a_b.chain);
					differs("gates", a_a.gates != a_b.gates);
					differs("ordered node", a_a.ordered != a_b.ordered);
					differs("fade nodes", !std::ranges::equal(a_a.fadeNodes, a_b.fadeNodes, {}, node, node));
					const bool owners = a_a.owners != a_b.owners || a_a.ownerType != a_b.ownerType || a_a.ownerID != a_b.ownerID || a_a.mainOwned != a_b.mainOwned;
					if (owners && !a_a.world && !a_b.world)
						leftOwners.insert(a_key);
					else
						differs("owners", owners);
					differs("world", a_a.world != a_b.world);
					differs("kept", a_a.kept != a_b.kept);
				});
				a_report.Members("under", under, a_other.under);
				a_report.Members("placement keys", placementKeys, a_other.placementKeys, [&](const void* a_geometry) { return leftOwners.contains(a_geometry); });
				a_report.leftOwners += leftOwners.size();
				a_report.Members("sorted", sorted, a_other.sorted);
				CompareOrder(a_other, a_report);
			}
			{
				const std::shared_lock lock(boundLock), otherLock(a_other.boundLock);
				a_report.Both("bound node", boundNodes, a_other.boundNodes, [&](const void* a_key, const BoundNode& a_a, const BoundNode& a_b) {
					if (a_a.keys != a_b.keys || a_a.owner != a_b.owner)
						a_report.Add("bound node: keys", a_key);
					if (a_a.world != a_b.world || a_a.kept != a_b.kept)
						a_report.Add("bound node: marks", a_key);
				});
				a_report.Members("bound keys", boundKeys, a_other.boundKeys);
				a_report.Members("bound under", boundUnder, a_other.boundUnder);
			}
			a_report.Marks("node record", nodes.Copy(), a_other.nodes.Copy());
			a_report.Marks("property record", properties.Copy(), a_other.properties.Copy());
			a_report.Marks("alpha record", alphas.Copy(), a_other.alphas.Copy());
			a_report.Marks("geometry record", geometries.Copy(), a_other.geometries.Copy());
			a_report.Both("placement", PlacementKeys(), a_other.PlacementKeys(), [](auto&&...) {});
			KeySet objects;
			for (auto* index : { this, &a_other }) {
				const std::scoped_lock lock(index->leftLock);
				for (const auto& [object, entry] : index->left)
					objects.insert(object);
			}
			a_report.checked += objects.size();
			for (const void* object : objects) {
				LeftObject one, two;
				const auto a = AnswerOf(object, one), b = a_other.AnswerOf(object, two);
				if (a == Answer::Left && b == Answer::Unknown)
					continue;
				if (a != b)
					a_report.Add("left object: answer", object, std::to_string(static_cast<int>(a)) + " against " + std::to_string(static_cast<int>(b)));
				else if (a == Answer::Left && one.owner && !two.owner)
					++a_report.leftOwners;
				else if (a == Answer::Left && (one.owner != two.owner || one.ownerType != two.ownerType || one.ownerID != two.ownerID))
					a_report.Add("left object: owner", object, std::to_string(one.ownerID) + " against " + std::to_string(two.ownerID));
			}
		}

		enum class Answer : std::uint8_t
		{
			Unknown,
			Left,
			Held
		};
		/** @brief Whether the index holds a_object by something in the world: what a leave notes as left (the checks'). */
		bool HeldInWorld(const void* a_object)
		{
			{
				const std::shared_lock lock(structureLock);
				const auto world = [&](const void* a_geometry) {
					const auto it = structures.find(a_geometry);
					return it != structures.end() && it->second.world;
				};
				if (world(a_object))
					return true;
				if (const auto it = under.find(a_object); it != under.end() && std::ranges::any_of(it->second, world))
					return true;
			}
			const std::shared_lock lock(boundLock);
			const auto it = boundNodes.find(a_object);
			return it != boundNodes.end() && it->second.world;
		}

		/** @brief What the index tells a reader of a_object (the checks'). */
		Answer AnswerOf(const void* a_object, LeftObject& a_left)
		{
			{
				const std::shared_lock lock(structureLock);
				if (structures.contains(a_object) || under.contains(a_object))
					return Answer::Held;
			}
			{
				const std::shared_lock lock(boundLock);
				if (boundNodes.contains(a_object))
					return Answer::Held;
			}
			return Left(a_object, &a_left) ? Answer::Left : Answer::Unknown;
		}

	private:
		/** @brief The references an operation lets go of, given to its caller once its locks are free. */
		struct Released
		{
			std::vector<NodeRef> nodes;
			std::vector<GeometryRef> geometries;
			template <class Release>
			void Give(Release&& a_release)
			{
				for (auto& reference : nodes)
					a_release(std::move(reference));
				for (auto& reference : geometries)
					a_release(std::move(reference));
			}
		};

		/** @brief Notes how long the lock taken just before it is held. */
		struct Hold
		{
			LeaveWork& work;
			std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
			explicit Hold(LeaveWork& a_work) :
				work(a_work) {}
			~Hold()
			{
				const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count();
				work.heldMaxNs = (std::max)(work.heldMaxNs, static_cast<std::uint64_t>(ns));
			}
		};

		/**
		* @brief a_run's next keys into its slice: the root itself when a_held has it, then a_under's members. False with the last.
		* From the last member to the first: a member that goes takes the last one into its place, and that one is done.
		*/
		template <class Held>
		static bool NextSlice(LeaveRun& a_run, const KeyMap& a_under, const Held& a_held)
		{
			auto& slice = a_run.slice;
			slice.clear();
			const auto it = a_under.find(a_run.leave.root);
			const std::size_t size = it != a_under.end() ? it->second.size() : 0;
			if (!a_run.begun) {
				a_run.begun = true;
				a_run.at = size;
				if (a_held.contains(a_run.leave.root))
					slice.push_back(a_run.leave.root);
			}
			a_run.at = (std::min)(a_run.at, size);
			while (a_run.at && slice.size() < kLeaveSlice)
				slice.push_back(it->second[--a_run.at]);
			return a_run.at != 0;
		}

		/** @brief The reference an object of a_structure leaves with: a_at is 0 for the geometry, i + 1 for its chain's node i. */
		static LeftObject LeftOf(const Structure& a_structure, std::size_t a_at)
		{
			for (std::size_t i = 0; i < a_structure.owners.size(); ++i)
				if (a_structure.ownersAt[i] >= a_at)
					return { 0, a_structure.owners[i], a_structure.ownerForms[i].first, a_structure.ownerForms[i].second };
			return {};
		}

		/**
		* @brief a_geometry's structure leaves the world by the detach numbered a_ticket: a_run's, which notes it and its nodes up to the
		* root as left, or with none the caller's, which ends its chain. False when it is not the world's or a newer edit decided it.
		* structureLock held unique.
		*/
		bool TakeStructure(const void* a_geometry, std::uint64_t a_ticket, LeaveRun* a_run, Released& a_released, LeaveWork& a_work)
		{
			const auto it = structures.find(a_geometry);
			if (it == structures.end() || !it->second.world)
				return false;
			auto& structure = it->second;
			if (structure.ticket > a_ticket) {
				++a_work.newer;
				return false;
			}
			const void* root = a_run ? a_run->leave.root : nullptr;
			if (a_run) {
				a_run->left.push_back({ a_geometry, LeftOf(structure, 0) });
				// The nodes above a noted one are noted too.
				for (std::size_t i = 0; a_geometry != root && i < structure.chain.size() && a_run->noted.insert(structure.chain[i]).second; ++i) {
					a_run->left.push_back({ structure.chain[i], LeftOf(structure, i + 1) });
					if (structure.chain[i] == root)
						break;
				}
			}
			++a_work.geometries;
			structure.world = false;
			structure.ticket = a_ticket;
			structuresDeparted.insert(a_geometry);
			if (!structure.kept)
				EraseStructure(it, a_released);
			else if (root)
				CutStructure(a_geometry, structure, root);
			return true;
		}

		/** @brief a_geometry's placement and records leave the world by a detach numbered a_ticket. */
		void TakeRecords(const void* a_geometry, std::uint64_t a_ticket)
		{
			DropPlacement(a_geometry, a_ticket);
			GeometryValues values;
			if (!geometries.Leave(a_geometry, a_ticket, values))
				return;
			// A shared property or alpha goes only when no in-world geometry uses it any more.
			properties.RemoveUser(values.property);
			properties.RemoveUser(values.layer);
			alphas.RemoveUser(values.alpha);
		}

		/** @brief The bound nodes among a_nodes leave the world by the detach of a_root, as TakeStructure. No lock held. */
		void TakeBound(const std::vector<const void*>& a_nodes, std::uint64_t a_ticket, const void* a_root, std::uint64_t a_now, Released& a_released, LeaveWork& a_work)
		{
			if (a_nodes.empty())
				return;
			KeySet sorting;  // the sort nodes of the structures that stay, which stay with them
			{
				const std::shared_lock lock(structureLock);
				for (const void* node : a_nodes)
					if (sorted.contains(node))
						sorting.insert(node);
			}
			std::vector<std::pair<const void*, LeftObject>> gone;
			const std::unique_lock lock(boundLock);
			const Hold hold(a_work);
			for (const void* node : a_nodes) {
				const auto it = boundNodes.find(node);
				if (it == boundNodes.end() || !it->second.world)
					continue;
				auto& bound = it->second;
				if (bound.ticket > a_ticket) {
					++a_work.newer;
					continue;
				}
				++a_work.nodes;
				gone.push_back({ node, { .owner = bound.owner, .ownerType = bound.ownerType, .ownerID = bound.ownerID, .bound = true } });
				nodes.Exit(node, a_ticket);
				bound.world = false;
				bound.ticket = a_ticket;
				boundDeparted.insert(node);
				if (!bound.kept && !sorting.contains(node) && nodes.DropUnkept(node))
					EraseBoundNode(it, a_released);
				else
					CutBound(node, bound, a_root);
			}
			if (!gone.empty())
				NoteLeft(gone, a_now, a_ticket);
		}

		/**
		* @brief a_bound's chain ends at a_root, a node on it or the node itself. One still the world's lets go of a reference above a_root. One
		* that left keeps the reference it left with. boundLock held unique.
		*/
		void CutBound(const void* a_node, BoundNode& a_bound, const void* a_root)
		{
			auto& chain = a_bound.chain;
			const std::size_t keep = a_node == a_root ? 0 : static_cast<std::size_t>(std::ranges::find(chain, a_root) - chain.begin()) + 1;
			for (std::size_t i = keep; i < chain.size(); ++i)
				Unlink(boundUnder, chain[i], a_node);
			if (keep < chain.size())
				chain.resize(keep);
			if (a_bound.world && a_bound.owner && a_bound.ownerAt > keep) {
				a_bound.owner = nullptr;
				a_bound.ownerType = {};
				a_bound.ownerID = {};
			}
		}

		/**
		* @brief a_structure's chain ends at a_root, a node on it or the geometry itself: the nodes, gates, sort nodes and references above go,
		* with their links. structureLock held unique. False when nothing was above.
		*/
		bool CutStructure(const void* a_geometry, Structure& a_structure, const void* a_root)
		{
			auto& chain = a_structure.chain;
			const std::size_t keep = a_geometry == a_root ? 0 : static_cast<std::size_t>(std::ranges::find(chain, a_root) - chain.begin()) + 1;
			if (keep >= chain.size())
				return false;
			thread_local std::vector<const void*> t_old, t_new;
			PlacementKeysOf(a_structure, t_old);
			const auto gone = [&](const void* a_node) { return std::find(chain.begin() + static_cast<std::ptrdiff_t>(keep), chain.end(), a_node) != chain.end(); };
			if (a_structure.ordered && gone(a_structure.ordered)) {
				Unlink(sorted, a_structure.ordered, a_geometry);
				a_structure.ordered = nullptr;
				a_structure.orderedIndex = kNotFound;
			}
			std::erase_if(a_structure.fadeNodes, [&](const auto& a_fade) {
				if (!gone(a_fade.first))
					return false;
				Unlink(sorted, a_fade.first, a_geometry);
				return true;
			});
			for (std::size_t i = keep; i < chain.size(); ++i)
				Unlink(under, chain[i], a_geometry);
			chain.resize(keep);
			std::erase_if(a_structure.gates, [&](const GateAt& a_gate) { return a_gate.at >= keep; });
			while (!a_structure.ownersAt.empty() && a_structure.ownersAt.back() > keep) {
				a_structure.ownersAt.pop_back();
				a_structure.ownerForms.pop_back();
				a_structure.owners.pop_back();
			}
			if (a_structure.owners.empty()) {
				a_structure.ownerType = {};
				a_structure.ownerID = {};
				a_structure.mainOwned = false;
			}
			PlacementKeysOf(a_structure, t_new);
			ForDifference(
				t_old, t_new, [&](const void* a_key) { Unlink(placementKeys, a_key, a_geometry); }, [&](const void* a_key) { placementKeys[a_key].insert(a_geometry); });
			// An object out of the world keeps the row it left with.
			if (a_structure.world)
				MarkStructure(a_geometry);
			return true;
		}

		/** @brief The records of a_pruning's slice that no kept set from its version on watches go, each under its shard's lock alone. */
		template <class V>
		static std::size_t DropOlder(Records<V>& a_records, const Pruning& a_pruning)
		{
			return static_cast<std::size_t>(std::ranges::count_if(a_pruning.slice, [&](const void* a_key) { return a_records.DropOlder(a_key, a_pruning.version); }));
		}

		/** @brief A structure and its links go. structureLock held unique. Returns the next one. */
		auto EraseStructure(typename KeyedMap<Structure>::iterator a_it, Released& a_released)
		{
			MarkStructure(a_it->first);
			UnlinkStructure(a_it->first, a_it->second);
			structuresDeparted.erase(a_it->first);
			a_released.geometries.emplace_back(std::move(a_it->second.geometry));
			return structures.erase(a_it);
		}

		/** @brief A bound node and its keys go. boundLock held unique. Returns the next one. */
		auto EraseBoundNode(typename KeyedMap<BoundNode>::iterator a_it, Released& a_released)
		{
			for (const void* key : a_it->second.keys)
				Unlink(boundKeys, key, a_it->first);
			for (const void* node : a_it->second.chain)
				Unlink(boundUnder, node, a_it->first);
			boundDeparted.erase(a_it->first);
			a_released.nodes.emplace_back(std::move(a_it->second.node));
			return boundNodes.erase(a_it);
		}

		static void SortUnique(std::vector<const void*>& a_keys)
		{
			std::ranges::sort(a_keys);
			a_keys.erase(std::ranges::unique(a_keys).begin(), a_keys.end());
		}

		/** @brief A structure changed or goes: the lane reads it again. structureLock held unique. */
		void MarkStructure(const void* a_geometry)
		{
			if (dirtyKept)
				structureDirty.push_back(a_geometry);
		}

		/** @brief Calls a_gone for each value of sorted a_old missing from sorted a_new, and a_came for each of a_new missing from a_old. */
		template <class Gone, class Came>
		static void ForDifference(const std::vector<const void*>& a_old, const std::vector<const void*>& a_new, Gone&& a_gone, Came&& a_came)
		{
			auto o = a_old.begin();
			auto n = a_new.begin();
			while (o != a_old.end() || n != a_new.end()) {
				if (n == a_new.end() || (o != a_old.end() && *o < *n))
					a_gone(*o++);
				else if (o == a_old.end() || *n < *o)
					a_came(*n++);
				else
					++o, ++n;
			}
		}

		/** @brief a_structure's ordinal under a_node. */
		static std::uint32_t OrdinalUnder(const Structure& a_structure, const void* a_node)
		{
			if (a_structure.ordered == a_node)
				return a_structure.orderedIndex;
			for (const auto& [node, index] : a_structure.fadeNodes)
				if (node == a_node)
					return index;
			return kNotFound;
		}

		/** @brief Whether both indexes' ordinals put each sort node's in-world geometries in the same order. Both structureLocks held. */
		void CompareOrder(const SceneIndex& a_other, IndexReport& a_report) const
		{
			std::vector<std::pair<std::uint32_t, std::uint32_t>> ordinals;
			for (const auto& [node, members] : sorted) {
				ordinals.clear();
				for (const void* geometry : members) {
					const auto a = structures.find(geometry);
					const auto b = a_other.structures.find(geometry);
					if (a != structures.end() && a->second.world && b != a_other.structures.end())
						ordinals.emplace_back(OrdinalUnder(a->second, node), OrdinalUnder(b->second, node));
				}
				std::ranges::sort(ordinals);
				a_report.checked += ordinals.size();
				for (std::size_t i = 1; i < ordinals.size(); ++i) {
					const auto& last = ordinals[i - 1];
					const auto& now = ordinals[i];
					if (now.second < last.second || (now.first == last.first) != (now.second == last.second)) {
						a_report.Add("order under a sort node", node);
						break;
					}
				}
			}
		}

		ankerl::unordered_dense::map<const void*, bool> PlacementKeys()
		{
			ankerl::unordered_dense::map<const void*, bool> keys;
			for (auto& shard : placements) {
				const std::scoped_lock lock(shard.lock);
				for (const auto& [geometry, entry] : shard.map)
					keys.emplace(geometry, true);
			}
			return keys;
		}

		const bool dirtyKept;
		std::atomic<std::uint32_t> placementsMarked{ 0 };  // as Records' dirtyMask
	};
}
