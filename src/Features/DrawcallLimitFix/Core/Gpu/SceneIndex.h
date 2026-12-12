#pragma once

#include "Features/DrawcallLimitFix/Core/Gpu/SceneIndexReport.h"
#include "Features/DrawcallLimitFix/Core/Gpu/SceneRecords.h"

#include <deque>

namespace DCLF::ScenePublish
{
	inline constexpr std::uint32_t kNotFound = 0xFFFFFFFEu;

	/** @brief A watched geometry's properties: shader, alpha and the layer (LayerPropertyOf). */
	struct GeometryValues
	{
		const void* property = nullptr;
		const void* alpha = nullptr;
		const void* layer = nullptr;
	};

	/**
	* @brief The scene family's index (ScenePublish.cpp): the records the events write, the watched geometries' structures, the watched
	* nodes, the placements, and the maps from a node or key to the objects an edit or a publish moves. It reads no engine memory: its
	* callers read the engine and hand it keys and values. An object's address is a key. The only engine objects it holds are the
	* references in its structures and bound nodes, and every operation that lets one go gives it to the caller.
	*
	* Any thread, and no operation assumes one. The locks are the members' own: structureLock, boundLock, leftLock and the shards'. No
	* operation takes a second one while it holds one, except a shard's under structureLock or boundLock.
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
		using KeyMap = ankerl::unordered_dense::map<const void*, KeySet>;
		using ListMap = ankerl::unordered_dense::map<const void*, std::vector<const void*>>;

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
			FormType ownerType{};             // the nearest reference's form type
			FormID ownerID{};                 // and its form ID
			bool mainOwned = false;           // its reference is the player or a projectile (written on the main thread)
			bool world = false;               // seeded at an in-world attach and not detached since: kept from a prune
			std::uint64_t kept = 0;
		};

		/** @brief A structure an edit made from its walk, outside the lock. */
		struct Walked
		{
			const void* geometry = nullptr;
			Structure structure;
		};

		using Ordinals = ankerl::unordered_dense::map<const void*, std::uint32_t>;  // geometry -> its ordinal under a sort node
		using SortNodes = std::vector<std::pair<const void*, Ordinals>>;

		/** @brief A watched node and the keys its writers publish it under. */
		struct BoundNode
		{
			NodeRef node{};  // held: a publish reads its bound
			std::vector<const void*> keys;
			const void* owner = nullptr;  // the nearest reference on its chain, its own included (a key)
			FormType ownerType{};
			FormID ownerID{};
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
		};

		/** @brief The objects an in-world detach takes out. */
		struct Leaving
		{
			std::vector<const void*> geometries, nodes;
			std::vector<std::pair<const void*, LeftObject>> left;  // both, with their owners
			// The detached root: the structures that stay for a kept set end their chains at it. Null: the caller relinks them (LinkWalked).
			const void* root = nullptr;
		};

		struct PlacementShard
		{
			std::mutex lock;
			ankerl::unordered_dense::map<const void*, typename Types::PlacementEntry> map;
		};

		// The objects in-world detaches took out in the last kLeftKeptNs, until an in-world attach brings them back. Kept for a time, not a
		// count: a coc unloads the whole exterior at once (about 100 000 objects), and the plans still name some of them after the load.
		// Bounded, so an address the engine reuses long after is not taken for one that left.
		static constexpr std::uint64_t kLeftKeptNs = 60'000'000'000;
		static constexpr std::size_t kLeftMost = 1u << 20;

		/** @brief As Records' constructor. */
		SceneIndex(std::atomic<std::uint64_t>& a_order, void (*a_wake)()) :
			nodes(a_order, a_wake), properties(a_order, a_wake), alphas(a_order, a_wake), geometries(a_order, a_wake), marks(a_wake != nullptr) {}
		SceneIndex(const SceneIndex&) = delete;
		SceneIndex& operator=(const SceneIndex&) = delete;

		// ---- The records: the other half's inputs, written by the events on their threads ----

		Records<typename Types::NodeValues> nodes;
		Records<typename Types::PropertyValues> properties;
		Records<typename Types::AlphaValues> alphas;
		Records<GeometryValues> geometries;

		// ---- The structures, and the maps an edit finds the geometries it changes through. Edits take the lock unique; the seal shared ----

		std::shared_mutex structureLock;
		ankerl::unordered_dense::map<const void*, Structure> structures;
		KeyMap under;          // node -> watched geometries with it on their chain. Sets: a cell's nodes are on thousands of chains.
		ListMap sorted;        // ordered or fade node -> geometries with an ordinal under it
		KeyMap placementKeys;  // move key -> watched geometries it names (StructureKeys), for the placements a writer's publish takes again
		std::vector<const void*> structureDirty;
		KeySet structuresDeparted;  // the structures that are not the world's: what a prune looks at

		// ---- The bound keys: the watched nodes each writer's publish key moves ----

		std::shared_mutex boundLock;
		ListMap boundKeys;  // a writer's key -> the watched nodes it moves, and the lights (their address with the low bit set)
		ankerl::unordered_dense::map<const void*, BoundNode> boundNodes;
		KeySet boundDeparted;  // the bound nodes that are not the world's

		// ---- Placements: the in-world geometries' transform halves, taken in write hooks ----

		std::array<PlacementShard, 32> placements;
		PlacementShard& PlacementShardOf(const void* a_geometry) { return placements[(reinterpret_cast<std::uintptr_t>(a_geometry) >> 5) % placements.size()]; }
		void DropPlacement(const void* a_geometry)
		{
			auto& shard = PlacementShardOf(a_geometry);
			const std::scoped_lock lock(shard.lock);
			shard.map.erase(a_geometry);
		}

		// ---- Objects that left the world: a kept item the sampling job's plans still name for a few frames after its detach ----

		std::mutex leftLock;
		ankerl::unordered_dense::map<const void*, LeftObject> left;
		std::deque<std::pair<std::uint64_t, const void*>> leftOrder;  // (detach time, object), oldest first

		void NoteLeft(const std::vector<std::pair<const void*, LeftObject>>& a_objects, std::uint64_t a_now)
		{
			const std::scoped_lock lock(leftLock);
			for (auto [object, entry] : a_objects) {
				entry.time = a_now;
				left.insert_or_assign(object, entry);
				leftOrder.emplace_back(a_now, object);
			}
			// An entry whose object came back, or left again later, no longer names its marker.
			while (!leftOrder.empty() && (leftOrder.size() > kLeftMost || a_now - leftOrder.front().first > kLeftKeptNs)) {
				const auto [time, object] = leftOrder.front();
				if (const auto it = left.find(object); it != left.end() && it->second.time == time)
					left.erase(it);
				leftOrder.pop_front();
			}
		}

		void NoteBack(const void* a_object)
		{
			const std::scoped_lock lock(leftLock);
			left.erase(a_object);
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

		/** @brief The move keys a structure's writers publish under: the geometry, its references (or every node above it when it has none) and its ordered node. */
		static void StructureKeys(const void* a_geometry, const Structure& a_structure, std::vector<const void*>& a_out)
		{
			a_out.clear();
			a_out.push_back(a_geometry);
			a_out.insert(a_out.end(), a_structure.owners.begin(), a_structure.owners.end());
			if (a_structure.owners.empty())
				a_out.insert(a_out.end(), a_structure.chain.begin(), a_structure.chain.end());
			if (a_structure.ordered)
				a_out.push_back(a_structure.ordered);
			SortUnique(a_out);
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
			StructureKeys(a_geometry, a_structure, t_keys);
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
			StructureKeys(a_geometry, a_structure, t_keys);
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
			StructureKeys(a_geometry, a_old, t_old);
			StructureKeys(a_geometry, a_new, t_new);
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
				const auto ordinal = a_ordinals.find(geometry);
				const std::uint32_t index = ordinal != a_ordinals.end() ? ordinal->second : kNotFound;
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
		* their kept version and world mark carried, and applies the ordinals under the sort nodes.
		*/
		void LinkWalked(std::vector<Walked>& a_walked, const SortNodes& a_ordinals)
		{
			const std::unique_lock lock(structureLock);
			for (auto& walked : a_walked) {
				auto [it, added] = structures.try_emplace(walked.geometry);
				if (added)
					LinkStructure(walked.geometry, walked.structure);
				else {
					RelinkStructure(walked.geometry, it->second, walked.structure);
					walked.structure.kept = it->second.kept;
					walked.structure.world |= it->second.world;
				}
				it->second = std::move(walked.structure);
				NoteWorld(structuresDeparted, walked.geometry, it->second.world);
				MarkStructure(walked.geometry);
			}
			for (const auto& [node, ordinals] : a_ordinals)
				ApplyOrdinals(node, ordinals);
		}

		/**
		* @brief a_leaving stops being the world's. What no kept set watched goes now; the rest goes at a prune once no kept set reads it.
		* a_release takes each engine reference let go, with no lock held.
		*/
		template <class Release>
		void Leave(const Leaving& a_leaving, std::uint64_t a_now, Release&& a_release)
		{
			NoteLeft(a_leaving.left, a_now);
			for (const void* geometry : a_leaving.geometries)
				DropPlacement(geometry);
			for (const void* geometry : a_leaving.geometries) {
				GeometryValues values;
				// A shared property or alpha goes only when no in-world geometry uses it any more.
				if (geometries.Leave(geometry, values)) {
					for (const void* key : { values.property, values.layer })
						if (properties.RemoveUser(key))
							properties.DropUnkept(key);
					if (alphas.RemoveUser(values.alpha))
						alphas.DropUnkept(values.alpha);
				}
			}
			Released released;
			KeySet sorting;  // the sort nodes of the structures that stay, which stay with them
			{
				const std::unique_lock lock(structureLock);
				for (const void* geometry : a_leaving.geometries) {
					const auto it = structures.find(geometry);
					if (it == structures.end())
						continue;
					it->second.world = false;
					structuresDeparted.insert(geometry);
					if (!it->second.kept)
						EraseStructure(it, released);
					else if (a_leaving.root)
						CutStructure(geometry, it->second, a_leaving.root);
				}
				for (const void* node : a_leaving.nodes)
					if (sorted.contains(node))
						sorting.insert(node);
			}
			{
				const std::unique_lock lock(boundLock);
				for (const void* node : a_leaving.nodes) {
					nodes.SetWorld(node, false);
					const auto it = boundNodes.find(node);
					if (it == boundNodes.end())
						continue;
					it->second.world = false;
					boundDeparted.insert(node);
					if (!it->second.kept && !sorting.contains(node) && nodes.DropUnkept(node))
						EraseBoundNode(it, released);
				}
			}
			released.Give(a_release);
		}

		/**
		* @brief a_root leaves its parent: the structures under it end their chains at it. Ordinals stay as they are, since only their order is
		* read and taking geometries away keeps the order of the rest. Returns how many structures it changed.
		*/
		std::size_t Cut(const void* a_root)
		{
			const std::unique_lock lock(structureLock);
			std::size_t cut = 0;
			if (const auto it = structures.find(a_root); it != structures.end())
				cut += CutStructure(a_root, it->second, a_root);
			const auto it = under.find(a_root);
			if (it == under.end())
				return cut;
			// Copied: an unlink can move the map's entries.
			const std::vector<const void*> members(it->second.begin(), it->second.end());
			for (const void* geometry : members)
				cut += CutStructure(geometry, structures.find(geometry)->second, a_root);
			return cut;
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
							DropPlacement(geometry);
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
				for (const auto& [node, bound] : boundNodes)
					for (const void* key : bound.keys)
						again.boundKeys[key].push_back(node);
				a_report.checked += boundNodes.size();
				a_report.Members("links: bound keys", boundKeys, again.boundKeys);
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
		* give each sort node's geometries. No operation may run beside it on either.
		* The engine can clear a node's reference after its subtree left the world. A handler that walks the live graph at a later detach
		* outside it then loses the reference, where a cut keeps the one the geometry left with. So such a structure's references and
		* placement keys are only counted (leftOwners): writers publish for the world's alone.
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
			}
			a_report.Marks("node record", nodes.Copy(), a_other.nodes.Copy());
			a_report.Marks("property record", properties.Copy(), a_other.properties.Copy());
			a_report.Marks("alpha record", alphas.Copy(), a_other.alphas.Copy());
			a_report.Marks("geometry record", geometries.Copy(), a_other.geometries.Copy());
			a_report.Both("placement", PlacementKeys(), a_other.PlacementKeys(), [](auto&&...) {});
			const std::scoped_lock lock(leftLock, a_other.leftLock);
			a_report.Both("left object", left, a_other.left, [&](const void* a_key, const LeftObject& a_a, const LeftObject& a_b) {
				if (a_a.owner != a_b.owner || a_a.ownerType != a_b.ownerType || a_a.ownerID != a_b.ownerID)
					a_report.Add("left object: owner", a_key);
			});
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
			StructureKeys(a_geometry, a_structure, t_old);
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
				a_structure.owners.pop_back();
			}
			if (a_structure.owners.empty()) {
				a_structure.ownerType = {};
				a_structure.ownerID = {};
				a_structure.mainOwned = false;
			}
			StructureKeys(a_geometry, a_structure, t_new);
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
		auto EraseStructure(typename ankerl::unordered_dense::map<const void*, Structure>::iterator a_it, Released& a_released)
		{
			UnlinkStructure(a_it->first, a_it->second);
			structuresDeparted.erase(a_it->first);
			a_released.geometries.emplace_back(std::move(a_it->second.geometry));
			return structures.erase(a_it);
		}

		/** @brief A bound node and its keys go. boundLock held unique. Returns the next one. */
		auto EraseBoundNode(typename ankerl::unordered_dense::map<const void*, BoundNode>::iterator a_it, Released& a_released)
		{
			for (const void* key : a_it->second.keys)
				Unlink(boundKeys, key, a_it->first);
			boundDeparted.erase(a_it->first);
			a_released.nodes.emplace_back(std::move(a_it->second.node));
			return boundNodes.erase(a_it);
		}

		static void SortUnique(std::vector<const void*>& a_keys)
		{
			std::ranges::sort(a_keys);
			a_keys.erase(std::ranges::unique(a_keys).begin(), a_keys.end());
		}

		/** @brief A structure changed: the entries that read it are composed again. structureLock held unique. */
		void MarkStructure(const void* a_geometry)
		{
			if (marks)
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

		/** @brief Whether both indexes' ordinals put each sort node's geometries in the same order. Both structureLocks held. */
		void CompareOrder(const SceneIndex& a_other, IndexReport& a_report) const
		{
			std::vector<std::pair<std::uint32_t, std::uint32_t>> ordinals;
			for (const auto& [node, members] : sorted) {
				ordinals.clear();
				for (const void* geometry : members) {
					const auto a = structures.find(geometry);
					const auto b = a_other.structures.find(geometry);
					if (a != structures.end() && b != a_other.structures.end())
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

		const bool marks;  // dirty keys are kept
	};
}
