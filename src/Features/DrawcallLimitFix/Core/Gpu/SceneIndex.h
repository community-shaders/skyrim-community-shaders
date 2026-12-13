#pragma once

#include "Features/DrawcallLimitFix/Core/Gpu/MemberSet.h"
#include "Features/DrawcallLimitFix/Core/Gpu/SceneIndexReport.h"

#include <ankerl/unordered_dense.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <mutex>
#include <shared_mutex>
#include <span>
#include <utility>
#include <vector>

namespace DCLF::ScenePublish
{
	inline constexpr std::uint32_t kNotFound = 0xFFFFFFFEu;

	/**
	* @brief Where each in-world geometry sorts (ScenePublish.cpp): its chain, its ordered node and its fade nodes, with its ordinal under each. It
	* reads no engine memory: its callers read the engine and hand it keys. An object's address is a key. The only engine objects it holds are
	* the references in its structures, and every operation that lets one go gives it to the caller.
	*
	* Any thread, and no operation assumes one. The locks are the members' own: structureLock and leftLock. leftLock may be taken under
	* structureLock, never the other way around.
	*
	* A detach is two steps. NoteLeave is the detaching thread's: it numbers the detach and marks its root, whatever the subtree's size.
	* LeaveSlice takes the subtree out later, on any thread, from the index alone. Edits are ordered by their numbers (tickets), not by when
	* they arrive: a leave takes only what an edit numbered before it brought, so an object attached again in between stays. An attach takes
	* its number before it reads the scene.
	*
	* Check and Compare are the diagnostics' (dclf.detach_check, tests/DrawcallLimitFixCPU/SceneIndexTests.cpp).
	*
	* Types names GeometryRef, the reference a structure holds.
	*/
	template <class Types>
	class SceneIndex
	{
	public:
		using GeometryRef = typename Types::GeometryRef;
		// The maps hold tens of thousands of entries. Segmented, a map that grows moves no values: an insert waits only for its buckets.
		template <class Value>
		using KeyedMap = ankerl::unordered_dense::segmented_map<const void*, Value>;
		using KeyMap = KeyedMap<MemberSet>;
		using ListMap = KeyedMap<std::vector<const void*>>;

		/** @brief An in-world geometry's place in the scene: what its forward sort needs. */
		struct Structure
		{
			GeometryRef geometry{};                  // held: an edit's walk reads it
			const void* ordered = nullptr;           // the nearest BSOrderedNode above it
			std::uint32_t orderedIndex = kNotFound;  // its ordinal under `ordered`
			// The BSFadeNodes on its chain with its ordinal under each: its property's fade node sorts it when no ordered node does.
			std::vector<std::pair<const void*, std::uint32_t>> fadeNodes;
			std::vector<const void*> chain;  // its parents, nearest first
			std::uint64_t ticket = 0;        // the attach that brought it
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

		/** @brief a_lists: what changes is listed in structureDirty, for a lane that takes it. */
		explicit SceneIndex(bool a_lists) :
			lists(a_lists) {}
		SceneIndex(const SceneIndex&) = delete;
		SceneIndex& operator=(const SceneIndex&) = delete;

		// ---- The structures, and the maps an edit finds the geometries it changes through. Edits take the lock unique ----

		std::shared_mutex structureLock;
		KeyedMap<Structure> structures;
		KeyMap under;                             // node -> geometries with it on their chain. Sets: a cell's nodes are on thousands of chains.
		ListMap sorted;                           // ordered or fade node -> geometries with an ordinal under it
		std::uint64_t newestLinked = 0;           // the highest number of an attach that linked a structure
		std::vector<const void*> structureDirty;  // changed since the lane looked

		// ---- The detaches ----

		std::mutex leftLock;
		ankerl::unordered_dense::map<const void*, LeftMark> marks;  // the roots of the detaches below
		std::atomic<std::uint32_t> markCount{ 0 };                  // marks' size, read without the lock
		std::deque<PendingLeave> pendingLeaves;                     // not begun, oldest first
		std::deque<PendingLeave> settlingLeaves;                    // done once, while an older attach was at work: done again after it
		std::atomic<std::uint32_t> leaves{ 0 };                     // both, and the ones under way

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

		/** @brief Whether a_structure, a_geometry's, left the world by a detach whose leave has not taken it yet. structureLock held. */
		bool Away(const void* a_geometry, const Structure& a_structure)
		{
			if (!markCount.load(std::memory_order_acquire))
				return false;
			const std::scoped_lock lock(leftLock);
			const auto away = [&](const void* a_key) {
				const auto it = marks.find(a_key);
				return it != marks.end() && it->second.left > a_structure.ticket;
			};
			return away(a_geometry) || std::ranges::any_of(a_structure.chain, away);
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
				return it != structures.end() && !Away(a_geometry, it->second);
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

		// ---- Operations. They take the locks they need ----

		/**
		* @brief Links a_walked, the structures of the attach numbered a_ticket (made outside the lock: the lane waits only for the link), in place of
		* the ones they replace, and applies the ordinals under the sort nodes. A structure a newer edit brought stays. The structures hold
		* their ordinals under a_ranges already: a_behind takes the nodes of those that a newer edit has geometries under, whose ordinals are
		* to be read again.
		*/
		void LinkWalked(std::vector<Walked>& a_walked, const SortNodes& a_ordinals, std::uint64_t a_ticket, std::span<const SortRange> a_ranges = {}, std::vector<const void*>* a_behind = nullptr)
		{
			const std::unique_lock lock(structureLock);
			newestLinked = (std::max)(newestLinked, a_walked.empty() ? 0 : a_ticket);
			for (auto& walked : a_walked) {
				walked.structure.ticket = a_ticket;
				auto [it, added] = structures.try_emplace(walked.geometry);
				if (added)
					LinkStructure(walked.geometry, walked.structure);
				else if (it->second.ticket > a_ticket)
					continue;
				else
					RelinkStructure(walked.geometry, it->second, walked.structure);
				it->second = std::move(walked.structure);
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

		/** @brief a_walked, walked again after an edit that brings nothing and takes nothing out, and the ordinals under their sort nodes (the check's). */
		void LinkAgain(std::vector<Walked>& a_walked, const SortNodes& a_ordinals)
		{
			const std::unique_lock lock(structureLock);
			for (auto& walked : a_walked)
				if (const auto it = structures.find(walked.geometry); it != structures.end()) {
					RelinkStructure(walked.geometry, it->second, walked.structure);
					walked.structure.ticket = it->second.ticket;
					it->second = std::move(walked.structure);
				}
			for (const auto& [node, ordinals] : a_ordinals)
				ApplyOrdinals(node, ordinals);
		}

		/** @brief a_ordinals, read again for the sort nodes that LinkWalked named. */
		void Order(const SortNodes& a_ordinals)
		{
			const std::unique_lock lock(structureLock);
			for (const auto& [node, ordinals] : a_ordinals)
				ApplyOrdinals(node, ordinals);
		}

		/** @brief What leaves did. */
		struct LeaveWork
		{
			std::uint64_t leaves = 0;  // finished
			std::uint64_t geometries = 0;
			std::uint64_t newer = 0;      // geometries listed under a root that a newer edit had brought back
			std::uint64_t again = 0;      // leaves done again after an older attach ended
			std::uint64_t late = 0;       // geometries only that second time found
			std::uint64_t heldMaxNs = 0;  // the longest hold of structureLock
		};

		/** @brief A leave under way, its caller's. */
		class LeaveRun
		{
			friend SceneIndex;
			PendingLeave leave;
			bool active = false;
			bool settled = false;  // no older attach was at work when it began
			bool again = false;
			bool begun = false;  // the first slice ran
			std::size_t at = 0;
			std::vector<const void*> slice;
		};
		enum class LeaveState : std::uint8_t
		{
			Idle,     // no leave is left
			Waiting,  // those left are too young, or wait for an older attach
			More
		};
		static constexpr std::size_t kLeaveSlice = 64;

		/** @brief a_geometries, listed from the live graph, go at once, by a detach numbered a_ticket (the check's). a_release as LeaveSlice's. */
		template <class Release>
		void Leave(std::span<const void* const> a_geometries, std::uint64_t a_ticket, Release&& a_release)
		{
			LeaveWork work;
			std::vector<GeometryRef> released;
			{
				const std::unique_lock lock(structureLock);
				for (const void* geometry : a_geometries)
					(void)TakeStructure(geometry, a_ticket, released, work);
			}
			Give(released, a_release);
		}

		/**
		* @brief The next kLeaveSlice geometries of a_run's leave, or of the oldest one when it has none. Any thread, with an a_run of its own.
		*
		* a_floor() gives a number: every attach numbered below it has ended. A leave that begins before all its older attaches have ended
		* is done all the same, and done again after them, so a slow attach holds back nothing but that second time.
		* Leaves noted after a_before are left for later. a_release takes each engine reference let go, with no lock held.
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
				a_run.begun = false;
			}
			const auto& leave = a_run.leave;
			std::vector<GeometryRef> released;
			bool more = false;
			{
				const auto before = a_work.geometries;
				const std::unique_lock lock(structureLock);
				const Hold hold(a_work);
				more = NextSlice(a_run);
				for (const void* geometry : a_run.slice)
					if (!leave.cut)
						(void)TakeStructure(geometry, leave.ticket, released, a_work);
					else if (const auto it = structures.find(geometry); it != structures.end() && it->second.ticket < leave.ticket)
						CutStructure(geometry, it->second, leave.root);
				if (a_run.again)
					a_work.late += a_work.geometries - before;
			}
			Give(released, a_release);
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
		* @brief a_root leaves its parent and stays the world's: the structures under it end their chains at it. Ordinals stay as they are, since only
		* their order is read and taking geometries away keeps the order of the rest. Returns how many structures it changed.
		*/
		std::size_t Cut(const void* a_root)
		{
			std::size_t cut = 0;
			const std::unique_lock lock(structureLock);
			if (const auto it = structures.find(a_root); it != structures.end())
				cut += CutStructure(a_root, it->second, a_root);
			if (const auto it = under.find(a_root); it != under.end()) {
				// Copied: an unlink can move the map's entries.
				const std::vector<const void*> members(it->second.begin(), it->second.end());
				for (const void* geometry : members)
					cut += CutStructure(geometry, structures.find(geometry)->second, a_root);
			}
			return cut;
		}

		// ---- The checks ----

		/** @brief The index against itself: both maps made again from the structures alone. No operation may run beside it. */
		void Check(IndexReport& a_report)
		{
			SceneIndex again(false);
			const std::shared_lock lock(structureLock);
			for (const auto& [geometry, structure] : structures)
				again.LinkStructure(geometry, structure);
			a_report.checked += structures.size();
			a_report.Members("links: under", under, again.under);
			a_report.Members("links: sorted", sorted, again.sorted);
		}

		/**
		* @brief This index against a_other, which another handler fed with the same edits. Ordinals are compared by the order they give each sort
		* node's geometries. No operation may run beside it on either.
		*/
		void Compare(SceneIndex& a_other, IndexReport& a_report)
		{
			const std::shared_lock lock(structureLock), otherLock(a_other.structureLock);
			a_report.Both("structure", structures, a_other.structures, [&](const void* a_key, const Structure& a_a, const Structure& a_b) {
				const auto differs = [&](const char* a_what, bool a_differs) {
					if (a_differs)
						a_report.Add(std::string("structure: ") + a_what, a_key);
				};
				const auto node = [](const auto& a_fade) { return a_fade.first; };
				differs("chain", a_a.chain != a_b.chain);
				differs("ordered node", a_a.ordered != a_b.ordered);
				differs("fade nodes", !std::ranges::equal(a_a.fadeNodes, a_b.fadeNodes, {}, node, node));
			});
			a_report.Members("under", under, a_other.under);
			a_report.Members("sorted", sorted, a_other.sorted);
			CompareOrder(a_other, a_report);
		}

		/** @brief Whether the index holds a_object: a geometry, or a node with one below it (the checks'). */
		bool Holds(const void* a_object)
		{
			const std::shared_lock lock(structureLock);
			return structures.contains(a_object) || under.contains(a_object);
		}

	private:
		template <class Release>
		static void Give(std::vector<GeometryRef>& a_released, Release&& a_release)
		{
			for (auto& reference : a_released)
				a_release(std::move(reference));
		}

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

		// ---- Links. structureLock held unique ----

		/** @brief The sort nodes a structure is linked under in `sorted`: its ordered node and its fade nodes, sorted and unique. */
		static void SortNodesOf(const Structure& a_structure, std::vector<const void*>& a_out)
		{
			a_out.clear();
			if (a_structure.ordered)
				a_out.push_back(a_structure.ordered);
			for (const auto& [node, index] : a_structure.fadeNodes)
				a_out.push_back(node);
			std::ranges::sort(a_out);
			a_out.erase(std::ranges::unique(a_out).begin(), a_out.end());
		}

		/** @brief a_member out of a_map[a_key], and the entry with its last member. */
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

		void LinkStructure(const void* a_geometry, const Structure& a_structure)
		{
			thread_local std::vector<const void*> t_keys;
			for (const void* node : a_structure.chain)
				under[node].insert(a_geometry);
			SortNodesOf(a_structure, t_keys);
			for (const void* node : t_keys)
				sorted[node].push_back(a_geometry);
		}

		void UnlinkStructure(const void* a_geometry, const Structure& a_structure)
		{
			thread_local std::vector<const void*> t_keys;
			for (const void* node : a_structure.chain)
				Unlink(under, node, a_geometry);
			SortNodesOf(a_structure, t_keys);
			for (const void* node : t_keys)
				Unlink(sorted, node, a_geometry);
		}

		/**
		* @brief Moves a_geometry's links from a_old to a_new, with the same result as UnlinkStructure(a_old) then LinkStructure(a_new).
		* Only the nodes that differ change: an edit mostly keeps the chain below the edited node.
		*/
		void RelinkStructure(const void* a_geometry, const Structure& a_old, const Structure& a_new)
		{
			thread_local std::vector<const void*> t_old, t_new;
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
				// One that is no longer under the node has left: it keeps the row it left with.
				const auto ordinal = a_ordinals.find(geometry);
				if (it == structures.end() || ordinal == a_ordinals.end())
					continue;
				auto& structure = it->second;
				if (structure.ordered == a_node)
					structure.orderedIndex = ordinal->second;
				for (auto& [fade, fadeIndex] : structure.fadeNodes)
					if (fade == a_node)
						fadeIndex = ordinal->second;
				MarkStructure(geometry);
			}
		}

		/**
		* @brief a_run's next geometries into its slice: the root itself when it is one, then those under it. False with the last.
		* From the last member to the first: a member that goes takes the last one into its place, and that one is done.
		*/
		bool NextSlice(LeaveRun& a_run) const
		{
			auto& slice = a_run.slice;
			slice.clear();
			const auto it = under.find(a_run.leave.root);
			const std::size_t size = it != under.end() ? it->second.size() : 0;
			if (!std::exchange(a_run.begun, true)) {
				a_run.at = size;
				if (structures.contains(a_run.leave.root))
					slice.push_back(a_run.leave.root);
			}
			a_run.at = (std::min)(a_run.at, size);
			while (a_run.at && slice.size() < kLeaveSlice)
				slice.push_back(it->second[--a_run.at]);
			return a_run.at != 0;
		}

		/** @brief a_geometry's structure goes by the detach numbered a_ticket. False when there is none or a newer edit brought it. */
		bool TakeStructure(const void* a_geometry, std::uint64_t a_ticket, std::vector<GeometryRef>& a_released, LeaveWork& a_work)
		{
			const auto it = structures.find(a_geometry);
			if (it == structures.end())
				return false;
			if (it->second.ticket > a_ticket) {
				++a_work.newer;
				return false;
			}
			++a_work.geometries;
			UnlinkStructure(a_geometry, it->second);
			a_released.emplace_back(std::move(it->second.geometry));
			structures.erase(it);
			return true;
		}

		/** @brief a_structure's chain ends at a_root, a node on it or the geometry itself: the nodes above go, with their links. False when nothing was above. */
		bool CutStructure(const void* a_geometry, Structure& a_structure, const void* a_root)
		{
			auto& chain = a_structure.chain;
			const std::size_t keep = a_geometry == a_root ? 0 : static_cast<std::size_t>(std::ranges::find(chain, a_root) - chain.begin()) + 1;
			if (keep >= chain.size())
				return false;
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
			MarkStructure(a_geometry);
			return true;
		}

		/** @brief A structure changed: the lane reads it again. */
		void MarkStructure(const void* a_geometry)
		{
			if (lists)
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

		const bool lists;
	};
}
