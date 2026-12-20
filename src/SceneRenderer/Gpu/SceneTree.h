#pragma once

#include "SceneRenderer/EngineAccess/Capture/NodeKinds.h"

#include <ORGModuleServices/Async/PagedArray.h>
#include <ORGModuleServices/Async/PinnedVersions.h>

#include <ankerl/unordered_dense.h>

#include <algorithm>
#include <cstdint>
#include <memory>
#include <tuple>
#include <utility>
#include <vector>

// The scene graph as one lane keeps it from the engine hooks' messages, and as any thread reads it from versions. No engine types, no engine
// reads and no locks: an object's address is a key.
namespace SceneRenderer::ScenePublish
{
	/** @brief An object as an attach's message brings it. */
	struct TreeObject
	{
		const void* key = nullptr;
		const void* reference = nullptr;
		std::uint32_t formID = 0;
		std::uint32_t parent = 0;  // its parent's place in the message. The first object's parent is the message's
		std::uint32_t slot = 0;    // in its parent's child list
		std::uint16_t kind = 0;    // SceneCapture::NodeKind
		std::uint8_t formType = 0;
		std::uint8_t gate = 0;  // as NodeRecord::gate
		std::uint8_t cullingMode = 0;
		bool shape = false;      // its gate tests its shape
		bool mainOwned = false;  // the main thread writes what its reference owns
	};

	/** @brief One change of the graph. Its number orders it among all others. */
	struct TreeMessage
	{
		enum class Kind : std::uint8_t
		{
			// root's whole subtree, as objects with each parent before its children, hangs under parent. Numbered before the subtree is read.
			Attached,
			// root leaves the parent it has, or is about to. parent is what it hangs under from now: null, or the named root that keeps it in the
			// world. Numbered before the engine's detach.
			Leaving,
			// The engine has taken root out of parent. Numbered after it: a capture on another thread that still found root there has a higher
			// number than Leaving's and a lower one than this. The root is alive when the number is taken, so it can't be a later object's end,
			// and the engine doesn't edit one child list from two threads, so it can't be back under the same parent by then.
			Left,
			// The engine moved root's children to other slots of its list. objects are those it has, with their slots. Numbered after the move.
			Slots
		};
		Kind kind = Kind::Attached;
		std::uint64_t number = 0;
		const void* root = nullptr;
		const void* parent = nullptr;
		std::uint32_t slot = 0;
		std::uint32_t thread = 0;  // whose hook sent it (ThreadNumber)
		std::vector<TreeObject> objects;
	};
	/** @brief The messages that brought an object. */
	struct TreeEntered
	{
		std::uint64_t version = 0;  // the first of the tree that has all of them
		std::uint64_t number = 0;   // the highest one, and whose hook sent it
		std::uint32_t thread = 0;
		void By(std::uint64_t a_number, std::uint32_t a_thread, std::uint64_t a_version)
		{
			version = a_version;
			if (number <= a_number)
				number = a_number, thread = a_thread;
		}
	};

	/** @brief What the attach's hook reads of a portal gate in its subtree. */
	struct TreeGate
	{
		std::uint32_t at = 0;  // its record's place in the capture
		std::uint8_t cullingMode = 0;
		bool shape = false;
	};

	/**
	* @brief a_nodes' objects for a message. a_nodes is a capture's node list: the root first, then its subtree depth first, with a node's
	* children in descending slot order (Engine::ForEachLive). a_gates are in the records' order. a_mainOwned(reference, form type) is whether
	* the main thread writes what the reference owns. False when the list is not such a walk.
	*/
	template <class Nodes, class MainOwned>
	bool TreeObjectsOf(const Nodes& a_nodes, const std::vector<TreeGate>& a_gates, MainOwned&& a_mainOwned, std::vector<TreeObject>& a_out)
	{
		struct Level
		{
			std::uint32_t at;    // its place in the list
			std::size_t before;  // the next child is in a slot below this one
		};
		std::vector<Level> levels;
		a_out.clear();
		a_out.reserve(std::size(a_nodes));
		auto gate = a_gates.begin();
		for (const auto& record : a_nodes) {
			const auto at = static_cast<std::uint32_t>(a_out.size());
			auto& object = a_out.emplace_back();
			object.key = record.key;
			if (at) {
				for (;; levels.pop_back()) {
					if (levels.empty())
						return false;
					auto& level = levels.back();
					const auto& children = a_nodes[level.at].children;
					auto slot = level.before;
					while (slot && children[slot - 1] != record.key)
						--slot;
					if (slot) {
						level.before = slot - 1;
						object.parent = level.at;
						object.slot = static_cast<std::uint32_t>(slot - 1);
						break;
					}
				}
			}
			if (record.userData) {
				object.reference = record.userData;
				object.formType = record.formType;
				object.formID = record.formID;
				object.mainOwned = a_mainOwned(record.userData, record.formType);
			}
			object.kind = record.kind;
			object.gate = record.gate;
			if (gate != a_gates.end() && gate->at == at) {
				object.cullingMode = gate->cullingMode;
				object.shape = gate->shape;
				++gate;
			}
			if (!record.children.empty())
				levels.push_back({ at, record.children.size() });
		}
		return true;
	}

	/** @brief The nodes whose bound or fade is read: what geometries sort by, fade nodes and multibound nodes. */
	inline constexpr std::uint32_t kWatchedKinds = SceneCapture::kKindOrdered | SceneCapture::kKindFadeNode | SceneCapture::kKindMultiBound;

	/** @brief The nodes that the geometries under them sort by: the nearest ordered one, or a property's fade node. */
	inline constexpr std::uint32_t kSortKinds = SceneCapture::kKindOrdered | SceneCapture::kKindFadeNode;
	inline constexpr std::uint32_t kNotFound = 0xFFFFFFFEu;

	/** @brief Where a geometry sorts. Its ordinal under a node is how many geometries come before it there, in the order of the engine's walk. */
	struct SortPlace
	{
		const void* ordered = nullptr;  // the nearest ordered node above it
		std::uint32_t orderedIndex = kNotFound;
		std::vector<std::pair<const void*, std::uint32_t>> fadeNodes;  // all above it, nearest first
		bool operator==(const SortPlace&) const = default;
	};

	inline constexpr std::uint32_t kNoEntry = ~std::uint32_t{ 0 };

	/** @brief Items found by their key, in pages with versions. Item has `key` and `hashed`, the next of its bucket. */
	template <class Item, std::size_t PageItems, std::size_t Buckets>
	class KeyedPages
	{
		static_assert((Buckets & (Buckets - 1)) == 0);
		static std::size_t BucketOf(const void* a_key) { return (reinterpret_cast<std::uintptr_t>(a_key) * 0x9E3779B97F4A7C15ull >> 32) & (Buckets - 1); }
		template <class Heads, class Items>
		static std::uint32_t FindIn(const Heads& a_heads, const Items& a_items, const void* a_key)
		{
			std::uint32_t at = a_heads.size() ? a_heads[BucketOf(a_key)] : kNoEntry;
			while (at != kNoEntry && a_items[at].key != a_key)
				at = a_items[at].hashed;
			return at;
		}

	public:
		class View
		{
		public:
			std::uint32_t Find(const void* a_key) const { return FindIn(heads, items, a_key); }
			const Item& operator[](std::uint32_t a_at) const { return items[a_at]; }
			std::uint32_t Size() const { return static_cast<std::uint32_t>(items.size()); }

		private:
			friend class KeyedPages;
			typename org::async::PagedArray<Item, PageItems>::View items;
			typename org::async::PagedArray<std::uint32_t, 256>::View heads;
		};

		KeyedPages() { heads.Grow(Buckets, kNoEntry); }
		std::uint32_t Find(const void* a_key) const { return FindIn(heads, items, a_key); }
		const Item& operator[](std::uint32_t a_at) const { return items[a_at]; }
		/** @brief The item to write, good until the next Add. */
		Item& Edit(std::uint32_t a_at) { return items.Edit(a_at); }
		std::uint32_t Add(const void* a_key)
		{
			if (free.empty()) {
				const auto from = static_cast<std::uint32_t>(items.size());
				items.Grow(from + 1, Item{});
				for (auto at = static_cast<std::uint32_t>(items.size()); at-- > from;)
					free.push_back(at);
			}
			const auto at = free.back();
			free.pop_back();
			auto& head = heads.Edit(BucketOf(a_key));
			auto& item = items.Edit(at);
			item = {};
			item.key = a_key;
			item.hashed = std::exchange(head, at);
			return at;
		}
		void Remove(std::uint32_t a_at)
		{
			const auto bucket = BucketOf(items[a_at].key);
			if (heads[bucket] == a_at)
				heads.Edit(bucket) = items[a_at].hashed;
			else {
				auto before = heads[bucket];
				while (items[before].hashed != a_at)
					before = items[before].hashed;
				items.Edit(before).hashed = items[a_at].hashed;
			}
			items.Edit(a_at) = {};
			free.push_back(a_at);
		}
		/** @brief The slots there are, the free ones too. */
		std::size_t Slots() const { return items.size(); }
		std::size_t Size() const { return items.size() - free.size(); }
		bool Changed() const { return items.Changed() || heads.Changed(); }
		View Seal()
		{
			View view;
			view.items = items.Seal();
			view.heads = heads.Seal();
			return view;
		}
		void Published(std::uint64_t a_epoch)
		{
			items.Published(a_epoch);
			heads.Published(a_epoch);
		}
		std::size_t Bytes() const { return items.Uses().bytes + heads.Uses().bytes; }
		std::size_t CurrentBytes() const { return items.Uses().current * PageItems * sizeof(Item) + Buckets * sizeof(std::uint32_t); }

	private:
		org::async::PagedArray<Item, PageItems> items;
		org::async::PagedArray<std::uint32_t, 256> heads;
		std::vector<std::uint32_t> free;
	};

	/**
	* @brief The graph and its versions. Messages may come in any order, with the same result as in the order of their numbers:
	* - An object keeps the parent of its highest-numbered link, or that it has none.
	* - A capture's child list has a number too. A link numbered below its parent's list is over, because the capture would have named the child.
	* - The engine's end of a link (Left) ends what that parent's captures said below its number, and no link to another parent: the object may
	*   have been attached elsewhere before the end got its number. Only the newest end is kept. An older one's parent needs none, since the
	*   newer detach's Leaving is above every capture that still found the object there.
	* So there is never a cycle either, at any moment: what puts a subtree under an object brings the subtree's lists.
	*
	* An object that left the world stays known for Types::kKeptFor, without a parent and with the owner it had: whoever may still name it
	* gets an answer. The tree lets go of its reference when the object leaves, so nothing it answers with is read from the object, only
	* what the entry stored: the engine may have freed it. It doesn't wait to be the last holder. Others wait for that too (the engine's
	* model database, HDT-SMP, Landscape Seams Fix), and the two would hold each other forever. A message that names a kept object's
	* address starts a new entry: the engine may have made another object there.
	*
	* Types names what the tree holds of an engine object: Ref, and Hold(key), called while the message keeps the object alive. Its
	* kObjectBuckets and kReferenceBuckets, powers of two, are about as many as the objects and the references there will be.
	*
	* One owner at a time calls everything but Read.
	*/
	template <class Types>
	class SceneTree
	{
	public:
		using Ref = typename Types::Ref;

		/** @brief The reference that owns an object: the nearest one, its own or one above it. */
		struct Owner
		{
			const void* reference = nullptr;
			std::uint32_t formID = 0;
			std::uint8_t formType = 0;
			bool operator==(const Owner&) const = default;
		};

		struct Entry
		{
			const void* key = nullptr;
			const void* reference = nullptr;
			std::uint64_t link = 0;  // the number of the message that set its parent, or that it has none
			std::uint64_t list = 0;  // the number of the newest capture it was in: its children, and what it is. 0: no capture yet
			std::uint32_t hashed = kNoEntry;
			std::uint32_t parent = kNoEntry;
			std::uint32_t child = kNoEntry, next = kNoEntry, before = kNoEntry;  // its children, in no order
			std::uint32_t slot = 0;
			std::uint32_t formID = 0;
			std::uint16_t kind = 0;
			std::uint8_t formType = 0;
			std::uint8_t gate = 0;
			std::uint8_t cullingMode = 0;
			bool shape = false;
			bool mainOwned = false;
			bool world = false;  // a named root (AddRoot): what hangs under it is in the world
			bool gone = false;   // it left and no message can still bring it back: the engine may have freed it and made another object there
			Owner former;        // without a parent: the owner its last parent gave it
			bool Geometry() const { return (kind & SceneCapture::kKindGeometry) != 0; }
		};
		/** @brief A reference and what answers to it: the geometries and the watched objects that have it or are below one that has. */
		struct Reference
		{
			const void* key = nullptr;
			const std::uint32_t* members = nullptr;  // their entries
			std::uint32_t count = 0;
			std::uint32_t hashed = kNoEntry;
			std::uint32_t carrier = kNoEntry;  // the owner's: the first object that has it
			bool dirty = false;                // the owner's
		};
		using Entries = KeyedPages<Entry, 32, Types::kObjectBuckets>;
		using References = KeyedPages<Reference, 64, Types::kReferenceBuckets>;

		struct Version
		{
			typename Entries::View entries;
			typename References::View references;
			std::uint64_t number = 0;
			// One more for every edit that can change which portal gates are above an object. Read it before the gates: the answer is then
			// never older than the number.
			std::uint64_t gates = 0;

			const Entry* Find(const void* a_key) const
			{
				const auto at = entries.Find(a_key);
				return at == kNoEntry ? nullptr : &entries[at];
			}
			/** @brief a_visit(entry) for each parent of a_entry, nearest first, at most a_most. A named root isn't one. Whether it is in the world. */
			template <class Visit>
			bool Above(const Entry& a_entry, std::size_t a_most, Visit&& a_visit) const
			{
				const Entry* at = &a_entry;
				for (std::size_t n = 0;; ++n) {
					if (at->parent == kNoEntry)
						return at->world;
					at = &entries[at->parent];
					if (n < a_most && !at->world)
						a_visit(*at);
				}
			}
			bool InWorld(const Entry& a_entry) const
			{
				return Above(a_entry, 0, [](const Entry&) {});
			}
			/** @brief a_entry's owner. One that left the world keeps the owner it left with. */
			Owner OwnerOf(const Entry& a_entry) const { return OwnerIn(entries, a_entry); }
			/** @brief a_visit(entry) for a_entry and everything under it, in the order of the slots. */
			template <class Visit>
			void Under(const Entry& a_entry, Visit&& a_visit) const
			{
				std::vector<std::uint32_t> toVisit;
				const auto list = [&](const Entry& a_node) {
					const auto from = toVisit.size();
					for (auto at = a_node.child; at != kNoEntry; at = entries[at].next)
						toVisit.push_back(at);
					std::sort(toVisit.begin() + static_cast<std::ptrdiff_t>(from), toVisit.end(), [&](std::uint32_t a_a, std::uint32_t a_b) { return entries[a_a].slot > entries[a_b].slot; });
				};
				a_visit(a_entry);
				list(a_entry);
				while (!toVisit.empty()) {
					const auto& entry = entries[toVisit.back()];
					toVisit.pop_back();
					a_visit(entry);
					list(entry);
				}
			}
			/**
			* @brief a_visit(key, SortPlace) for each geometry in the world whose place may be another one since a_keys were moved (TakeMoved): those
			* under the topmost node that sorts above a key, or under the key. An unknown key has none.
			*/
			template <class Visit>
			void SortPlaces(const std::vector<const void*>& a_keys, Visit&& a_visit) const
			{
				std::vector<std::uint32_t> tops;
				for (const void* key : a_keys) {
					const auto found = entries.Find(key);
					if (found == kNoEntry)
						continue;
					auto top = found, at = found;
					for (; entries[at].parent != kNoEntry; at = entries[at].parent)
						if (entries[entries[at].parent].kind & kSortKinds)
							top = entries[at].parent;
					if (entries[at].world)
						tops.push_back(top);
				}
				std::ranges::sort(tops);
				tops.erase(std::ranges::unique(tops).begin(), tops.end());
				struct Sorts
				{
					std::size_t depth;
					std::uint32_t node;
					std::uint32_t before;  // the geometries the walk had passed when it got there
				};
				std::vector<Sorts> sorts;  // the nodes the walk is in that sort
				std::vector<std::pair<std::uint32_t, std::size_t>> toVisit;
				SortPlace place;
				for (const auto top : tops) {
					std::uint32_t geometries = 0;
					sorts.clear();
					toVisit.assign(1, { top, 0 });
					while (!toVisit.empty()) {
						const auto [at, depth] = toVisit.back();
						toVisit.pop_back();
						const auto& entry = entries[at];
						while (!sorts.empty() && sorts.back().depth >= depth)
							sorts.pop_back();
						if (entry.Geometry()) {
							place.ordered = nullptr;
							place.orderedIndex = kNotFound;
							place.fadeNodes.clear();
							for (auto sort = sorts.rbegin(); sort != sorts.rend(); ++sort) {
								const auto& node = entries[sort->node];
								const auto index = geometries - sort->before;
								if (!place.ordered && (node.kind & SceneCapture::kKindOrdered))
									place.ordered = node.key, place.orderedIndex = index;
								if (node.kind & SceneCapture::kKindFadeNode)
									place.fadeNodes.emplace_back(node.key, index);
							}
							a_visit(entry.key, std::as_const(place));
							++geometries;
						} else if (entry.kind & kSortKinds)
							sorts.push_back({ depth, at, geometries });
						const auto from = toVisit.size();
						for (auto child = entry.child; child != kNoEntry; child = entries[child].next)
							toVisit.emplace_back(child, depth + 1);
						std::sort(toVisit.begin() + static_cast<std::ptrdiff_t>(from), toVisit.end(), [&](const auto& a_a, const auto& a_b) { return entries[a_a.first].slot > entries[a_b.first].slot; });
					}
				}
			}
			/** @brief What answers to a_reference, null for one that nothing has. In the world or not. */
			const Reference* MembersOf(const void* a_reference) const
			{
				const auto at = references.Find(a_reference);
				return at == kNoEntry ? nullptr : &references[at];
			}
			/**
			* @brief Whether a_entry's bound and fade are read: what geometries sort by, a fade node, a multibound node and the topmost object of a
			* reference, which the sun lists its geometries under.
			*/
			bool Watched(const Entry& a_entry) const { return WatchedIn(entries, a_entry); }
			/** @brief Whether a_entry's values are read. While it is, the tree holds the object for this version's readers. */
			bool Kept(const Entry& a_entry) const { return !a_entry.gone && (a_entry.Geometry() || Watched(a_entry)); }
			/**
			* @brief a_visit(entry) for the geometries and the watched objects that answer to a writer's a_key, some of them twice: what has that
			* reference; or the object itself, with what is below it and has no reference when it has none either, or all of it below an
			* ordered node.
			*/
			template <class Visit>
			void Answering(const void* a_key, Visit&& a_visit) const
			{
				const auto visit = [&](const Entry& a_entry) {
					if (Kept(a_entry))
						a_visit(a_entry);
				};
				if (const auto* row = MembersOf(a_key))
					for (std::uint32_t n = 0; n < row->count; ++n)
						a_visit(entries[row->members[n]]);
				const auto* entry = Find(a_key);
				if (!entry)
					return;
				visit(*entry);
				const bool ordered = (entry->kind & SceneCapture::kKindOrdered) != 0;
				if (ordered || !OwnerOf(*entry).reference)
					Below(*entry, [&](const Entry& a_entry) {
						if (!ordered && a_entry.reference)
							return false;
						visit(a_entry);
						return true;
					});
			}
			/** @brief a_visit(entry) for the object a_key and what is below it, whatever it answers to: the geometries and the watched objects. */
			template <class Visit>
			void KeptUnder(const void* a_key, Visit&& a_visit) const
			{
				const auto visit = [&](const Entry& a_entry) {
					if (Kept(a_entry))
						a_visit(a_entry);
					return true;
				};
				if (const auto* entry = Find(a_key)) {
					visit(*entry);
					Below(*entry, visit);
				}
			}

		private:
			/** @brief a_enter(entry) for what is below a_entry, in no order: whether to go on below it. */
			template <class Enter>
			void Below(const Entry& a_entry, Enter&& a_enter) const
			{
				const Entry* at = &a_entry;
				for (bool down = true;;) {
					if (down && at->child != kNoEntry)
						at = &entries[at->child];
					else {
						while (at != &a_entry && at->next == kNoEntry)
							at = &entries[at->parent];
						if (at == &a_entry)
							return;
						at = &entries[at->next];
					}
					down = a_enter(*at);
				}
			}
		};
		using Reader = typename org::async::PinnedVersion<Version>::Reader;

		SceneTree() = default;
		/** @brief No reader may be left. */
		~SceneTree()
		{
			for (std::uint32_t row = 0; row < references.Slots(); ++row)
				KeepMembers(row);
		}
		SceneTree(const SceneTree&) = delete;
		SceneTree& operator=(const SceneTree&) = delete;

		/** @brief What the owner's calls did. */
		struct Counts
		{
			std::uint64_t objects = 0;       // brought by messages
			std::uint64_t behind = 0;        // brought or ended by a message older than what the tree had
			std::uint64_t leftOut = 0;       // links that ended because a newer child list didn't name them
			std::uint64_t foundLeaving = 0;  // links that a capture made while their end was under way
			std::uint64_t slotsMoved = 0;    // children a newer message found in another slot of the same parent
			std::uint64_t removed = 0;
			std::uint64_t strangers = 0;  // removed without a capture, though something was attached to it: a parent that no message brought
			std::uint64_t versions = 0;
			std::uint64_t memberBuilds = 0, membersBuilt = 0;
			std::size_t longest = 0;     // the most members of one reference
			std::uint64_t kept = 0;      // left the world and stayed known
			std::uint64_t replaced = 0;  // kept entries a newer message named, which started again
		};
		Counts counts;

		/** @brief a_key is a place in the world that no capture brings: what has no parent in the engine but is drawn hangs under one. */
		void AddRoot(const void* a_key)
		{
			const auto at = Known(a_key);
			if (!std::exchange(entries.Edit(at).world, true))
				--strangers;
		}

		void Apply(const TreeMessage& a_message)
		{
			if (a_message.kind == TreeMessage::Kind::Left) {
				End(Known(a_message.root), a_message.parent, a_message.number);
				return;
			}
			if (a_message.kind == TreeMessage::Kind::Leaving) {
				Link(Known(a_message.root), a_message.parent ? Known(a_message.parent) : kNoEntry, 0, a_message.number);
				return;
			}
			if (a_message.kind == TreeMessage::Kind::Slots) {
				const auto root = Known(a_message.root);
				for (const auto& object : a_message.objects)
					Link(Known(object.key), root, object.slot, a_message.number);
				return;
			}
			counts.objects += a_message.objects.size();
			// What a gate does may have changed as well.
			gates += std::ranges::any_of(a_message.objects, [](const TreeObject& a_object) { return a_object.gate != 0; });
			places.clear();
			for (const auto& object : a_message.objects) {
				const auto at = Known(object.key);
				places.push_back(at);
				if (entries[at].list <= a_message.number)
					Describe(at, object);
				else
					++counts.behind;
			}
			// With the next version.
			lastEntered = counts.versions + 1;
			for (const auto at : places)
				sides[at].entered.By(a_message.number, a_message.thread, lastEntered);
			// The root's new parent last, with its old one gone first: an object that was above the root may be under it now, and links that
			// are over may still say so. In between there would be a cycle.
			const auto root = places.front();
			if (entries[root].link <= a_message.number && entries[root].parent != kNoEntry && entries[entries[root].parent].key != a_message.parent)
				Unlink(root);
			for (std::size_t n = 1; n < places.size(); ++n)
				Link(places[n], places[a_message.objects[n].parent], a_message.objects[n].slot, a_message.number);
			// The children the lists don't name have an older link.
			for (const auto at : places)
				if (entries[at].list <= a_message.number)
					EndUnnamed(at, a_message.number);
			Link(root, a_message.parent ? Known(a_message.parent) : kNoEntry, a_message.slot, a_message.number);
		}

		/**
		* @brief Takes apart what hangs under no named root, at most a_most objects. Every message numbered below a_floor that gives a parent has
		* to be applied: the caller reads the floor before it takes the messages. A plain end that comes later finds nothing left to end. a_now is
		* a time in kKeptFor's unit. False when there is more to do at this floor.
		*/
		bool Collect(std::uint64_t a_floor, std::size_t a_most, std::uint64_t a_now)
		{
			for (std::size_t looked = ended.size(); looked && a_most; --looked) {
				const auto at = ended.back();
				ended.pop_back();
				if (entries[at].parent != kNoEntry || entries[at].world) {
					sides[at].ended = false;
					continue;
				}
				// An older message may still come: for the object, and would find nothing that says it left, or what brings it back with the
				// children it got since.
				if ((std::max)({ entries[at].link, sides[at].from, sides[at].named }) >= a_floor) {
					waiting.push_back(at);
					continue;
				}
				// Its children first: each is an end of its own now, and may have come later than it.
				const auto children = ended.size();
				while (entries[at].child != kNoEntry)
					Unlink(entries[at].child);
				looked += ended.size() - children;
				if (sides[at].described)
					Keep(at, a_now);
				else
					Remove(at);
				--a_most;
			}
			const bool done = ended.empty();
			ended.insert(ended.end(), waiting.begin(), waiting.end());
			waiting.clear();
			LookAtKept(a_most, a_now);
			return done;
		}

		/** @brief Makes what changed since the last call a version. a_letGo(Ref) for the objects no reader can have any more. */
		template <class LetGo>
		void Publish(LetGo&& a_letGo)
		{
			for (const auto at : dirty)
				if (references[at].dirty)
					ListMembers(at);
			dirty.clear();
			// References let go of with nothing else changed still need a version: only a retired version's end hands them back.
			if (entries.Changed() || references.Changed() || !last || !goneRefs.empty()) {
				auto next = std::make_unique<Version>(Version{ entries.Seal(), references.Seal(), ++counts.versions, gates });
				const auto epoch = current.Publish(next.get());
				retired.Add(epoch, Gone{ std::move(last), std::move(goneMembers), std::move(goneRefs) });
				goneMembers.clear();
				goneRefs.clear();
				last = std::move(next);
				entries.Published(epoch);
				references.Published(epoch);
			}
			retired.Collect([&](Gone&& a_gone) {
				for (auto& ref : a_gone.refs)
					a_letGo(std::move(ref));
			});
		}

		/** @brief Up to a_most more of the kept objects in the round under way (LookAtKept). False while the round has more. */
		bool TidyKept(std::size_t a_most, std::uint64_t a_now)
		{
			LookAtKept(a_most, a_now);
			return !keptLeft;
		}
		/** @brief Any thread. Null before the first Publish. */
		Reader Read() const { return current.Read(); }
		/** @brief The owner's: the last version, after the first Publish. */
		const Version& Last() const { return *last; }
		/** @brief What brought a_key, and the last version that brought anything. */
		TreeEntered EnteredWith(const void* a_key) const
		{
			const auto at = entries.Find(a_key);
			return at == kNoEntry ? TreeEntered{} : sides[at].entered;
		}
		std::uint64_t LastEntered() const { return lastEntered; }
		/** @brief What hangs somewhere else than at the last call, or in another slot, or sorts another way (SortPlaces). What is below it isn't named. */
		std::vector<const void*> TakeMoved() { return std::exchange(moved, {}); }
		/** @brief The objects that were taken apart since the last call. */
		std::vector<const void*> TakeApart() { return std::exchange(apart, {}); }

		std::size_t Size() const { return entries.Size(); }
		/** @brief The ends that wait for an older message, or for their turn. */
		std::size_t Ending() const { return ended.size(); }
		/** @brief The objects that left the world and are still known. */
		std::size_t Kept() const { return keptNow; }
		/** @brief The objects whose reference the tree holds: those in the world that a capture described. */
		std::size_t Held() const { return heldNow; }
		/** @brief The objects that only a link named so far. */
		std::size_t Strangers() const { return strangers; }
		std::size_t Bytes() const { return entries.Bytes() + references.Bytes(); }
		std::size_t VersionBytes() const { return entries.CurrentBytes() + references.CurrentBytes(); }
		/** @brief Versions that wait for a reader. */
		std::size_t Waiting() const { return retired.Size(); }

	private:
		struct Side
		{
			Ref ref{};
			std::uint32_t carrierNext = kNoEntry, carrierBefore = kNoEntry;
			const void* parent = nullptr;  // the newest Left's
			std::uint64_t from = 0;        // and its number: that parent's links below it are over
			std::uint64_t named = 0;       // the newest message that made it a parent, or whose child list showed that its link is over
			std::uint64_t out = 0;         // when it was taken apart
			TreeEntered entered;
			bool ended = false;            // listed
			bool kept = false;             // listed
			bool described = false;
			bool held = false;  // ref is one
		};
		struct Gone
		{
			std::unique_ptr<Version> version;
			std::vector<std::unique_ptr<const std::uint32_t[]>> members;
			std::vector<Ref> refs;
		};

		std::uint32_t Known(const void* a_key)
		{
			auto at = entries.Find(a_key);
			// What a message names now is a new object or the old one back; either way the entry starts again. The old one's numbers no
			// longer order anything: no older message could still come when it was kept.
			if (at != kNoEntry && sides[at].kept) {
				Remove(at);
				++counts.replaced;
				at = kNoEntry;
			}
			if (at == kNoEntry) {
				at = entries.Add(a_key);
				sides.resize(entries.Slots());
				sides[at] = {};
				++strangers;
				Ends(at);
			}
			return at;
		}
		template <class In>
		static Owner OwnerIn(const In& a_entries, const Entry& a_entry)
		{
			for (const Entry* at = &a_entry;; at = &a_entries[at->parent]) {
				if (at->reference)
					return { at->reference, at->formID, at->formType };
				if (at->parent == kNoEntry)
					return at->former;
			}
		}
		template <class In>
		static bool WatchedIn(const In& a_entries, const Entry& a_entry)
		{
			return (!a_entry.Geometry() && (a_entry.kind & kWatchedKinds)) ||
			       (a_entry.reference && (a_entry.parent == kNoEntry || a_entries[a_entry.parent].reference != a_entry.reference));
		}
		/** @brief a_at has no parent: Collect looks at it. */
		void Ends(std::uint32_t a_at)
		{
			if (!std::exchange(sides[a_at].ended, true))
				ended.push_back(a_at);
		}

		void Link(std::uint32_t a_at, std::uint32_t a_parent, std::uint32_t a_slot, std::uint64_t a_number)
		{
			if (entries[a_at].link > a_number) {
				++counts.behind;
				return;
			}
			if (a_parent != kNoEntry && entries[a_parent].list > a_number) {
				sides[a_at].named = (std::max)(sides[a_at].named, entries[a_parent].list);
				a_parent = kNoEntry;
				++counts.leftOut;
			} else if (a_parent != kNoEntry && sides[a_at].from > a_number && sides[a_at].parent == entries[a_parent].key) {
				a_parent = kNoEntry;
				++counts.foundLeaving;
			}
			if (a_parent != kNoEntry)
				sides[a_parent].named = (std::max)(sides[a_parent].named, a_number);
			const bool same = a_parent != kNoEntry && entries[a_at].parent == a_parent;
			if (entries[a_at].parent != a_parent) {
				if (entries[a_at].parent != kNoEntry)
					Unlink(a_at);
				if (a_parent != kNoEntry) {
					const auto next = entries[a_parent].child;
					entries.Edit(a_parent).child = a_at;
					if (next != kNoEntry)
						entries.Edit(next).before = a_at;
					auto& entry = entries.Edit(a_at);
					entry.parent = a_parent;
					entry.next = next;
					MarkAbove(a_parent);
					gates += entries[a_at].gate || entries[a_parent].gate;
					// One that was taken apart has something under it again.
					if (entries[a_parent].parent == kNoEntry && !entries[a_parent].world)
						Ends(a_parent);
				}
			}
			auto& entry = entries.Edit(a_at);
			counts.slotsMoved += same && entry.slot != a_slot;
			if (a_parent != kNoEntry && (!same || entry.slot != a_slot))
				moved.push_back(entry.key);
			entry.link = a_number;
			entry.slot = a_slot;
			if (a_parent == kNoEntry)
				Ends(a_at);
		}
		/** @brief a_at leaves its parent's children. Its link keeps its number. */
		void Unlink(std::uint32_t a_at)
		{
			const auto [parent, next, before] = std::tuple(entries[a_at].parent, entries[a_at].next, entries[a_at].before);
			MarkAbove(parent);
			gates += entries[a_at].gate || entries[parent].gate;
			const auto former = OwnerIn(entries, entries[parent]);
			if (before != kNoEntry)
				entries.Edit(before).next = next;
			else
				entries.Edit(parent).child = next;
			if (next != kNoEntry)
				entries.Edit(next).before = before;
			auto& entry = entries.Edit(a_at);
			entry.parent = entry.next = entry.before = kNoEntry;
			entry.former = former;
			Ends(a_at);
		}
		/** @brief The engine took a_at out of a_parent before a_number was taken. */
		void End(std::uint32_t a_at, const void* a_parent, std::uint64_t a_number)
		{
			auto& side = sides[a_at];
			if (side.from < a_number) {
				side.from = a_number;
				side.parent = a_parent;
			}
			const auto parent = entries[a_at].parent;
			if (parent != kNoEntry && entries[parent].key == a_parent && entries[a_at].link < a_number) {
				Unlink(a_at);
				++counts.foundLeaving;
			}
		}
		/** @brief a_at's child list is the capture's numbered a_number, whose children are linked. */
		void EndUnnamed(std::uint32_t a_at, std::uint64_t a_number)
		{
			entries.Edit(a_at).list = a_number;
			for (auto child = entries[a_at].child; child != kNoEntry;) {
				const auto next = entries[child].next;
				if (entries[child].link < a_number) {
					// What ended it has a lower number, and may still come with another parent.
					sides[child].named = (std::max)(sides[child].named, a_number);
					Unlink(child);
					++counts.leftOut;
				}
				child = next;
			}
		}
		void Describe(std::uint32_t a_at, const TreeObject& a_object)
		{
			auto& side = sides[a_at];
			if (!std::exchange(side.described, true))
				--strangers;
			if (!std::exchange(side.held, true)) {
				side.ref = Types::Hold(a_object.key);
				++heldNow;
			}
			const void* const held = entries[a_at].reference;
			const auto was = entries[a_at].kind;
			auto& entry = entries.Edit(a_at);
			entry.reference = a_object.reference;
			entry.formID = a_object.formID;
			entry.formType = a_object.formType;
			entry.kind = a_object.kind;
			entry.gate = a_object.gate;
			entry.cullingMode = a_object.cullingMode;
			entry.shape = a_object.shape;
			entry.mainOwned = a_object.mainOwned;
			entry.gone = false;
			if (held != a_object.reference) {
				LetGoOf(a_at, held);
				Carry(a_at, a_object.reference);
			}
			if ((was ^ entry.kind) & (kWatchedKinds | SceneCapture::kKindGeometry)) {
				moved.push_back(entry.key);
				MarkAbove(a_at);
			}
		}
		void Remove(std::uint32_t a_at)
		{
			auto& side = sides[a_at];
			LetGoOf(a_at, entries[a_at].reference);
			if (side.held) {
				goneRefs.push_back(std::move(side.ref));
				--heldNow;
			}
			keptNow -= side.kept;
			if (!side.described) {
				--strangers;
				counts.strangers += side.named != 0;
			}
			side = {};
			entries.Remove(a_at);
			++counts.removed;
		}

		/** @brief a_at left the world with nothing under it, and no older message can bring it back. */
		void Keep(std::uint32_t a_at, std::uint64_t a_now)
		{
			auto& side = sides[a_at];
			side.ended = false;
			side.out = a_now;
			apart.push_back(entries[a_at].key);
			entries.Edit(a_at).gone = true;
			// Its reference is only the owner it had from now: the engine may free it and use its address again.
			if (entries[a_at].reference) {
				const auto owner = OwnerIn(entries, entries[a_at]);
				LetGoOf(a_at, owner.reference);
				auto& entry = entries.Edit(a_at);
				entry.former = owner;
				entry.reference = nullptr;
			}
			// The engine may free it from now: the version readers that may still read it keep it alive until they're done (Publish).
			if (std::exchange(side.held, false)) {
				goneRefs.push_back(std::move(side.ref));
				--heldNow;
			}
			if (!std::exchange(side.kept, true)) {
				kept.push_back(a_at);
				++counts.kept;
				++keptNow;
			}
		}
		/** @brief At most a_most of the kept objects, all of them once in kRound: what left kKeptFor ago goes. */
		void LookAtKept(std::size_t a_most, std::uint64_t a_now)
		{
			if (!keptLeft && a_now >= nextRound) {
				keptLeft = kept.size();
				nextRound = a_now + Types::kRound;
			}
			const auto drop = [&] {
				kept[keptLeft] = kept.back();
				kept.pop_back();
			};
			for (; keptLeft && a_most; --a_most) {
				const auto at = kept[--keptLeft];
				// A message named its address and a new entry took its place (Known), or this slot is another entry's now, listed again
				// if it is kept.
				if (!sides[at].kept) {
					drop();
					continue;
				}
				if (a_now - sides[at].out >= Types::kKeptFor) {
					Remove(at);
					drop();
				}
			}
		}

		void Mark(const void* a_reference)
		{
			if (!a_reference)
				return;
			const auto at = references.Find(a_reference);
			if (references[at].dirty)
				return;
			references.Edit(at).dirty = true;
			dirty.push_back(at);
		}
		/** @brief What is under a_at changed: so did the members of its reference and of those above it. */
		void MarkAbove(std::uint32_t a_at)
		{
			const void* same = nullptr;
			for (; a_at != kNoEntry; a_at = entries[a_at].parent)
				if (const void* reference = entries[a_at].reference; reference != same)
					Mark(same = reference);
		}
		void Carry(std::uint32_t a_at, const void* a_reference)
		{
			if (!a_reference)
				return;
			auto row = references.Find(a_reference);
			if (row == kNoEntry)
				row = references.Add(a_reference);
			const auto next = std::exchange(references.Edit(row).carrier, a_at);
			if (next != kNoEntry)
				sides[next].carrierBefore = a_at;
			sides[a_at].carrierNext = next;
			sides[a_at].carrierBefore = kNoEntry;
			Mark(a_reference);
		}
		void LetGoOf(std::uint32_t a_at, const void* a_reference)
		{
			if (!a_reference)
				return;
			const auto row = references.Find(a_reference);
			auto& side = sides[a_at];
			if (side.carrierBefore != kNoEntry)
				sides[side.carrierBefore].carrierNext = side.carrierNext;
			else
				references.Edit(row).carrier = side.carrierNext;
			if (side.carrierNext != kNoEntry)
				sides[side.carrierNext].carrierBefore = side.carrierBefore;
			side.carrierNext = side.carrierBefore = kNoEntry;
			if (references[row].carrier != kNoEntry) {
				Mark(a_reference);
				return;
			}
			KeepMembers(row);
			references.Remove(row);
		}
		/** @brief The row's members stay for the readers of the versions that have them. */
		void KeepMembers(std::uint32_t a_row)
		{
			if (const auto* list = references[a_row].members)
				goneMembers.emplace_back(list);
		}
		/** @brief The row's members, again. */
		void ListMembers(std::uint32_t a_row)
		{
			const void* const reference = references[a_row].key;
			members.clear();
			for (auto carrier = references[a_row].carrier; carrier != kNoEntry; carrier = sides[carrier].carrierNext) {
				// One above it has the reference as well, and lists what is under this one.
				bool listed = false;
				for (auto up = entries[carrier].parent; up != kNoEntry && !listed; up = entries[up].parent)
					listed = entries[up].reference == reference;
				if (listed)
					continue;
				walk.assign(1, carrier);
				while (!walk.empty()) {
					const auto at = walk.back();
					walk.pop_back();
					if (entries[at].Geometry() || WatchedIn(entries, entries[at]))
						members.push_back(at);
					for (auto child = entries[at].child; child != kNoEntry; child = entries[child].next)
						walk.push_back(child);
				}
			}
			KeepMembers(a_row);
			auto& row = references.Edit(a_row);
			row.dirty = false;
			row.count = static_cast<std::uint32_t>(members.size());
			row.members = nullptr;
			if (!members.empty()) {
				auto list = std::make_unique<std::uint32_t[]>(members.size());
				std::ranges::copy(members, list.get());
				row.members = list.release();
			}
			++counts.memberBuilds;
			counts.membersBuilt += members.size();
			counts.longest = (std::max)(counts.longest, members.size());
		}

		Entries entries;
		References references;
		std::vector<Side> sides;           // by entry
		std::vector<std::uint32_t> ended;  // the objects that had no parent when they were listed
		std::vector<std::uint32_t> kept;   // and those that were taken apart since
		std::size_t keptLeft = 0;          // how many of kept this round has still to look at
		std::size_t keptNow = 0;           // how many are kept: kept may list a slot twice, or one no longer kept
		std::size_t heldNow = 0;
		std::uint64_t nextRound = 0;
		std::uint64_t gates = 0;
		std::vector<std::uint32_t> dirty;  // references, some of them gone since
		std::size_t strangers = 0;
		std::vector<std::unique_ptr<const std::uint32_t[]>> goneMembers;  // since the last version
		std::vector<Ref> goneRefs;
		std::unique_ptr<Version> last;
		org::async::PinnedVersion<Version> current;
		org::async::Retired<Gone> retired;
		// Kept for their memory.
		std::vector<std::uint32_t> places, waiting, walk, members;
		std::vector<const void*> apart, moved;
		std::uint64_t lastEntered = 0;
	};
}
