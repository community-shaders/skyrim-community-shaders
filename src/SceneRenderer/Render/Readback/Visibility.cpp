// The visibility readback. VisibilityEventsCS reports main-camera visibility changes as GPU events.
// The depth commit arms and harvests them on the render thread, and a task on DCLF's executor decodes them into verdicts.
// The main thread then writes them as kAccumulated at Main::Update's entry, on the roots DCLF lists and their geometry.
// See dclf-architecture.md, "The visibility events".

#include "SceneRenderer/Render/Internal.h"
#include "SceneRenderer/Render/Direct/Cull.h"
#include "Utils/Zones.h"
#include "SceneRenderer/EngineAccess/EngineReleases.h"
#include "SceneRenderer/Scene/Coordinator/EntrySpaceTable.h"
#include "SceneRenderer/EngineAccess/Walkers.h"
#include "RenderGraph/Fatal.h"
#include "Snapshot/EngineReads.h"
#include <bit>
#include <OpenRenderGraph/Host/HostAccess.h>

namespace SceneRenderer
{
	using namespace Draws;

	namespace
	{
		using Readback = VisibilityReadback;

		// Lock-free stack of CPU batches. Any thread pushes, and the frame start takes it whole.
		org::runtime::IntrusiveStack<Readback::Batch, &Readback::Batch::next, org::runtime::QueueTeardown::Leak> cpuVisibility;

		inline constexpr std::uint32_t kUnlisted = ~0u;
		// An object's share in its plain entry.
		inline constexpr std::uint8_t kShareListed = 1, kShareVisible = 2, kShareResidue = 4;

		/** @brief The decode task's state. A pass visits only slots that can have changed, plus the objects those changes reach.
		 * Only a reset, a camera cut or a refresh visits everything. */
		struct VisibilityDecode
		{
			struct Expiry
			{
				std::uint32_t frame = 0;  // the frame it went out of view
				std::uint32_t slot = 0;
				bool root = false;
				bool operator>(const Expiry& a_other) const { return frame > a_other.frame; }
			};
			MarkedList roots, objects, entries;
			std::vector<Expiry> expiries;        // a min-heap by frame
			LogCursor changes;                   // tables.changeLog
			std::uint64_t rootEpoch = 0;         // root states' journal epoch the root classes were judged at
			bool rootsHeld = false;
			std::uint32_t cutVisited = 0;        // the cut whose pass visited everything
			std::uint32_t resetEpoch = 0;        // the reported words' epoch the verdicts are of
			std::shared_ptr<const EntrySpace> candidates;  // the snapshot entryMembers indexes into
			// Per root slot: class as last judged (0 not written, 1 owned, 2 wide), node, and the object slots under it.
			std::vector<std::uint8_t> rootClass;
			std::vector<const void*> rootNode;
			std::vector<std::vector<std::uint32_t>> rootMembers;
			// Per object slot: its root and plain entry with its place in each list, its share in the entry, and its last judged occupant.
			std::vector<std::uint32_t> objectRoot, objectRootAt, objectEntry, objectEntryAt;
			std::vector<std::uint8_t> objectShare;
			std::vector<const void*> objectGeometry;
			ankerl::unordered_dense::map<const void*, std::uint32_t> geometrySlot;
			// Per plain entry: its object slots, and how many count as listed, in view, or engine residue.
			std::vector<std::vector<std::uint32_t>> entryMembers;
			std::vector<std::uint32_t> entryListed, entryVisible, entryResidue;
			// CS_DCLF_STATS counters since the last line.
			std::uint64_t serial = 0, passes = 0, prepareNs = 0, visits = 0, wholePasses = 0;
		};

		/** @brief The decode task's state, made on first use. Only the decode task touches it. */
		VisibilityDecode& DecodeOf(Readback& a_readback)
		{
			if (!a_readback.decodeState)
				a_readback.decodeState = std::make_shared<VisibilityDecode>();
			return *static_cast<VisibilityDecode*>(a_readback.decodeState.get());
		}

		/** @brief Clears the verdicts at a new reset epoch, whose first frame reports everything in view again. */
		void StartAgain(Readback& a_readback, VisibilityDecode& a_decode)
		{
			a_readback.roots.assign(a_readback.roots.size(), {});
			a_readback.objects.assign(a_readback.objects.size(), {});
			a_readback.rootApplied.assign(a_readback.rootApplied.size(), 0u);
			a_readback.objectApplied.assign(a_readback.objectApplied.size(), 0u);
			a_readback.decodedFrame = a_readback.previousDecodedFrame = 0;
			a_decode.expiries.clear();
		}

		/** @brief Judge a_slot again once the window reaches a_frame, the frame it went out of view. */
		void Expire(VisibilityDecode& a_decode, std::uint32_t a_frame, std::uint32_t a_slot, bool a_root)
		{
			a_decode.expiries.push_back({ a_frame, a_slot, a_root });
			std::push_heap(a_decode.expiries.begin(), a_decode.expiries.end(), std::greater<>{});
		}

		/** @brief Applies one batch to the verdicts, against its frame's tables. Each slot it touches is visited. True when they started again. */
		bool Apply(Readback& a_readback, VisibilityDecode& a_decode, const Readback::Batch& a_batch)
		{
			const auto& tables = *a_batch.tables;
			const auto rootList = Extensions::RootListOf(tables);
			const bool reset = a_batch.reset || (a_batch.resetEpoch && a_batch.resetEpoch != a_decode.resetEpoch);
			if (reset)
				StartAgain(a_readback, a_decode);
			if (a_batch.resetEpoch)
				a_decode.resetEpoch = a_batch.resetEpoch;
			if (a_readback.roots.size() < rootList.rows.size()) {
				a_readback.roots.resize(rootList.rows.size());
				a_readback.rootApplied.resize(rootList.rows.size(), 0u);
			}
			if (a_readback.objects.size() < tables.objects.size()) {
				a_readback.objects.resize(tables.objects.size());
				a_readback.objectApplied.resize(tables.objects.size(), 0u);
			}
			const std::uint32_t frame = a_batch.frame;
			std::uint64_t stale = 0;
			for (const VisibilityEvent& event : a_batch.events) {
				// The fade track's own events are not verdicts.
				if (event.kind >= kVisibilityKindRootFade)
					continue;
				const bool visible = (event.bits & kVisibilityBitVisible) != 0;
				if (event.kind == kVisibilityKindRoot) {
					// Must match its listing in its frame's tables and be no older than the last applied event.
					if (event.slot >= rootList.rows.size() || rootList.rows[event.slot].generation != event.generation || !rootList.nodes[event.slot] ||
						frame < a_readback.rootApplied[event.slot]) {
						++stale;
						continue;
					}
					a_readback.rootApplied[event.slot] = frame;
					auto& root = a_readback.roots[event.slot];
					root.generation = event.generation;
					root.known = (event.bits & kVisibilityBitVerdict) != 0;
					if (root.visible && !visible) {
						root.outFrame = frame;
						Expire(a_decode, frame, event.slot, true);
					}
					root.visible = visible;
					if (visible)
						root.lastFrame = frame;
					a_decode.roots.Add(event.slot);
				} else {
					if (event.slot >= tables.objects.size() || !tables.objectGeometry[event.slot] || frame < a_readback.objectApplied[event.slot]) {
						++stale;
						continue;
					}
					a_readback.objectApplied[event.slot] = frame;
					auto& object = a_readback.objects[event.slot];
					if (object.visible && !visible) {
						object.outFrame = frame;
						Expire(a_decode, frame, event.slot, false);
					}
					object.visible = visible;
					if (visible)
						object.lastFrame = frame;
					a_decode.objects.Add(event.slot);
				}
			}
			if (frame > a_readback.decodedFrame) {
				a_readback.previousDecodedFrame = a_readback.decodedFrame;
				a_readback.decodedFrame = frame;
			}
			a_readback.batches.fetch_add(1, std::memory_order_relaxed);
			a_readback.events.fetch_add(a_batch.events.size(), std::memory_order_relaxed);
			a_readback.stale.fetch_add(stale, std::memory_order_relaxed);
			return reset;
		}

		struct Pass
		{
			Readback& readback;
			VisibilityDecode& decode;
			const SceneTables& tables;
			const Api::RootListView& rootList;
			const EntrySpace* candidates;
			std::uint32_t entries;      // the candidates' index space
			std::size_t roots, objects;
			std::uint32_t window;        // the older of the last two decoded frames
			bool cutPending, full;
			Readback::Writes& list;
		};

		/** @brief Takes a_slot out of its owner's list. a_of holds each slot's owner and a_at its place there. */
		void Unlist(std::vector<std::vector<std::uint32_t>>& a_lists, std::vector<std::uint32_t>& a_of, std::vector<std::uint32_t>& a_at, std::uint32_t a_slot)
		{
			const std::uint32_t owner = a_of[a_slot];
			if (owner == kUnlisted)
				return;
			auto& list = a_lists[owner];
			const std::uint32_t at = a_at[a_slot];
			list[at] = list.back();
			a_at[list[at]] = at;
			list.pop_back();
			a_of[a_slot] = kUnlisted;
		}

		void List(std::vector<std::vector<std::uint32_t>>& a_lists, std::vector<std::uint32_t>& a_of, std::vector<std::uint32_t>& a_at, std::uint32_t a_slot,
			std::uint32_t a_owner)
		{
			if (a_lists.size() <= a_owner)
				a_lists.resize(std::size_t(a_owner) + 1);
			a_of[a_slot] = a_owner;
			a_at[a_slot] = static_cast<std::uint32_t>(a_lists[a_owner].size());
			a_lists[a_owner].push_back(a_slot);
		}

		void SizeRoots(VisibilityDecode& a_decode, std::size_t a_count)
		{
			if (a_decode.rootClass.size() >= a_count)
				return;
			a_decode.rootClass.resize(a_count, 0u);
			a_decode.rootNode.resize(a_count, nullptr);
			if (a_decode.rootMembers.size() < a_count)
				a_decode.rootMembers.resize(a_count);
		}

		void SizeObjects(VisibilityDecode& a_decode, std::size_t a_count)
		{
			if (a_decode.objectRoot.size() >= a_count)
				return;
			a_decode.objectRoot.resize(a_count, kUnlisted);
			a_decode.objectRootAt.resize(a_count, 0u);
			a_decode.objectEntry.resize(a_count, kUnlisted);
			a_decode.objectEntryAt.resize(a_count, 0u);
			a_decode.objectShare.resize(a_count, 0u);
			a_decode.objectGeometry.resize(a_count, nullptr);
		}

		void SizeEntries(VisibilityDecode& a_decode, std::size_t a_count)
		{
			if (a_decode.entryListed.size() >= a_count)
				return;
			a_decode.entryListed.resize(a_count, 0u);
			a_decode.entryVisible.resize(a_count, 0u);
			a_decode.entryResidue.resize(a_count, 0u);
			if (a_decode.entryMembers.size() < a_count)
				a_decode.entryMembers.resize(a_count);
		}

		/** @brief Sets an object's share in its plain entry. The entry is visited when its counts move. */
		void Share(VisibilityDecode& a_decode, std::uint32_t a_object, std::uint8_t a_share)
		{
			const std::uint8_t previous = a_decode.objectShare[a_object];
			if (previous == a_share)
				return;
			a_decode.objectShare[a_object] = a_share;
			const std::uint32_t entry = a_decode.objectEntry[a_object];
			if (entry == kUnlisted)
				return;
			const auto count = [&](std::uint8_t a_bits, bool a_add) {
				const auto step = [&](std::uint32_t& a_counter) { a_counter = a_add ? a_counter + 1 : a_counter - 1; };
				if (a_bits & kShareListed)
					step(a_decode.entryListed[entry]);
				if (a_bits & kShareVisible)
					step(a_decode.entryVisible[entry]);
				if (a_bits & kShareResidue)
					step(a_decode.entryResidue[entry]);
			};
			count(previous, false);
			count(a_share, true);
			a_decode.entries.Add(entry);
		}

		/** @brief Writes a root slot when it differs from the last ask. A changed class or node visits the objects under it. */
		void JudgeRoot(Pass& a_pass, std::uint32_t a_root)
		{
			auto& readback = a_pass.readback;
			auto& decode = a_pass.decode;
			SizeRoots(decode, std::size_t(a_root) + 1);
			const auto& rootList = a_pass.rootList;
			const void* node = a_root < a_pass.roots ? rootList.nodes[a_root] : nullptr;
			std::uint8_t rootClass = 0;
			if (!node || a_root >= rootList.rows.size()) {
				// Forget the last write so the slot writes again if it returns.
				node = nullptr;
				if (a_root < readback.rootWritten.size())
					readback.rootWritten[a_root] = Readback::kWrittenNone;
			} else {
				const auto& row = rootList.rows[a_root];
				const bool entryOwned = (row.bits & kFadeRootEntryOwned) != 0;
				rootClass = entryOwned ? 1 : 2;
				bool visible = a_pass.cutPending;
				const bool listed = a_root < readback.roots.size() && readback.roots[a_root].generation == row.generation && readback.roots[a_root].known;
				if (!visible)
					visible = !listed || readback.roots[a_root].visible || readback.roots[a_root].outFrame > a_pass.window;
				const std::uint8_t wanted = visible ? Readback::kWrittenSet : Readback::kWrittenClear;
				const std::uint8_t wideBit = entryOwned ? 0 : 1;
				if (a_pass.full || readback.rootWritten[a_root] != wanted || readback.rootWrittenGeneration[a_root] != row.generation ||
					readback.rootWrittenWide[a_root] != wideBit) {
					readback.rootWritten[a_root] = wanted;
					readback.rootWrittenGeneration[a_root] = row.generation;
					readback.rootWrittenWide[a_root] = wideBit;
					a_pass.list.writes.push_back({ const_cast<void*>(node), node, visible, Readback::kWriteRoot, !entryOwned });
				}
			}
			if (rootClass == decode.rootClass[a_root] && node == decode.rootNode[a_root])
				return;
			// Its geometry takes its class. Listing or unlisting a node as a fade root also flips its plain entry's geometry.
			for (const std::uint32_t object : decode.rootMembers[a_root])
				decode.objects.Add(object);
			if (a_pass.candidates)
				for (const void* changed : { decode.rootNode[a_root], node })
					if (const auto it = changed ? a_pass.candidates->entries.find(static_cast<const RE::NiAVObject*>(changed)) : a_pass.candidates->entries.end();
						it != a_pass.candidates->entries.end() && it->second < decode.entryMembers.size())
						for (const std::uint32_t object : decode.entryMembers[it->second])
							decode.objects.Add(object);
			decode.rootClass[a_root] = rootClass;
			decode.rootNode[a_root] = node;
		}

		/** @brief Indexes an object slot's geometry by node and records its place under its root. */
		inline void IndexObject(VisibilityDecode& a_decode, std::uint32_t a_object, RE::BSGeometry* a_geometry, bool a_drawn, std::uint32_t a_root)
		{
			auto& decode = a_decode;
			auto* geometry = a_geometry;
			const std::uint32_t root = a_root;
			if (decode.objectGeometry[a_object] != geometry) {
				if (const auto it = decode.geometrySlot.find(decode.objectGeometry[a_object]); it != decode.geometrySlot.end() && it->second == a_object)
					decode.geometrySlot.erase(it);
				if (geometry)
					decode.geometrySlot.insert_or_assign(geometry, a_object);
				decode.objectGeometry[a_object] = geometry;
			}
			if (const std::uint32_t memberOf = a_drawn && root != kNoFadeRoot ? root : kUnlisted; memberOf != decode.objectRoot[a_object]) {
				Unlist(decode.rootMembers, decode.objectRoot, decode.objectRootAt, a_object);
				if (memberOf != kUnlisted) {
					SizeRoots(decode, std::size_t(memberOf) + 1);
					List(decode.rootMembers, decode.objectRoot, decode.objectRootAt, a_object, memberOf);
				}
			}
		}

		/** @brief A drawn object's class (1 owned, 2 wide) and the root it writes through. */
		struct ObjectClass
		{
			std::uint8_t objectClass = 0;
			const void* rootNode = nullptr;
			std::uint32_t entry = EntrySpace::kNone, entryOf = kUnlisted;
		};

		inline ObjectClass ClassifyObject(Pass& a_pass, std::uint32_t a_object, RE::BSGeometry* a_geometry, bool a_drawn, std::uint32_t a_root)
		{
			auto& readback = a_pass.readback;
			const auto& decode = a_pass.decode;
			const auto& rootList = a_pass.rootList;
			auto* geometry = a_geometry;
			const std::uint32_t root = a_root;
			ObjectClass out;
			auto& objectClass = out.objectClass;
			auto& rootNode = out.rootNode;
			auto& entry = out.entry;
			auto& entryOf = out.entryOf;
			const auto* candidates = a_pass.candidates;
			if (a_drawn) {
				if (root != kNoFadeRoot && root < a_pass.roots && root < decode.rootClass.size() && decode.rootClass[root]) {
					objectClass = decode.rootClass[root];
					rootNode = rootList.nodes[root];
				} else if (root == kNoFadeRoot && candidates) {
					if (readback.objectEntryGeometry[a_object] != geometry) {
						readback.objectEntryGeometry[a_object] = geometry;
						readback.objectEntry[a_object] = EntrySpace::kNone;
						if (const auto it = candidates->geometries.find(geometry); it != candidates->geometries.end() && it->second < candidates->geometryEntry.size())
							readback.objectEntry[a_object] = candidates->geometryEntry[it->second];
					}
					entry = readback.objectEntry[a_object];
					if (entry < a_pass.entries && candidates->entryNodes[entry]) {
						entryOf = entry;
						if (!rootList.Contains(candidates->entryNodes[entry])) {
							objectClass = 2;
							rootNode = candidates->entryNodes[entry];
						} else {
							entry = EntrySpace::kNone;
						}
					} else {
						entry = EntrySpace::kNone;
					}
				}
			}
			return out;
		}

		/** @brief Moves an object slot to its plain entry's list. A move takes its share out first. */
		inline void ListUnderEntry(Pass& a_pass, std::uint32_t a_object, std::uint32_t a_entryOf)
		{
			auto& readback = a_pass.readback;
			auto& decode = a_pass.decode;
			const std::uint32_t entryOf = a_entryOf;
			// The cached entry holds only while the object is listed under it.
			if (entryOf == kUnlisted && a_object < readback.objectEntryGeometry.size())
				readback.objectEntryGeometry[a_object] = nullptr;
			if (entryOf != decode.objectEntry[a_object]) {
				Share(decode, a_object, 0);
				Unlist(decode.entryMembers, decode.objectEntry, decode.objectEntryAt, a_object);
				if (entryOf != kUnlisted) {
					SizeEntries(decode, std::size_t(entryOf) + 1);
					List(decode.entryMembers, decode.objectEntry, decode.objectEntryAt, a_object, entryOf);
				}
			}
		}

		/** @brief Writes an object slot when it differs from the last ask, and lists it under its root and plain entry. */
		void JudgeObject(Pass& a_pass, std::uint32_t a_object)
		{
			auto& readback = a_pass.readback;
			auto& decode = a_pass.decode;
			const auto& tables = a_pass.tables;
			SizeObjects(decode, std::size_t(a_object) + 1);
			const bool held = a_object < a_pass.objects;
			auto* geometry = held ? tables.objectGeometry[a_object] : nullptr;
			const bool drawn = geometry && !tables.IsLayer(a_object);
			const auto& rootList = a_pass.rootList;
			const std::uint32_t root = held ? rootList.RootOf(a_object) : kNoFadeRoot;
			IndexObject(decode, a_object, geometry, drawn, root);
			auto [objectClass, rootNode, entry, entryOf] = ClassifyObject(a_pass, a_object, geometry, drawn, root);
			ListUnderEntry(a_pass, a_object, entryOf);
			// A wide geometry DCLF does not draw in the main view, such as engine residue or shadow-only, gets no verdict.
			// Its bit stays the engine cull's.
			std::uint8_t share = 0;
			if (objectClass == 2 && a_object < tables.objects.size() &&
				(!(tables.objects[a_object].flags & kObjectMember) || (tables.objects[a_object].flags & (kObjectNoBindings | kObjectShadowOnly | kObjectFree)))) {
				if (entry != EntrySpace::kNone)
					share = kShareResidue;
				objectClass = 0;
			}
			if (!objectClass) {
				Share(decode, a_object, share);
				if (a_object < readback.objectWrittenGeometry.size())
					readback.objectWrittenGeometry[a_object] = nullptr;
				return;
			}
			bool visible = a_pass.cutPending;
			if (!visible && a_object < readback.objects.size())
				visible = readback.objects[a_object].visible || readback.objects[a_object].outFrame > a_pass.window;
			if (entry != EntrySpace::kNone)
				share = visible ? kShareListed | kShareVisible : kShareListed;
			Share(decode, a_object, share);
			const std::uint8_t wideBit = objectClass == 2 ? 1 : 0;
			const std::uint8_t wanted = visible ? Readback::kWrittenSet : Readback::kWrittenClear;
			if (!a_pass.full && readback.objectWritten[a_object] == wanted && readback.objectWrittenGeometry[a_object] == geometry &&
				readback.objectWrittenWide[a_object] == wideBit)
				return;
			readback.objectWritten[a_object] = wanted;
			readback.objectWrittenGeometry[a_object] = geometry;
			readback.objectWrittenWide[a_object] = wideBit;
			a_pass.list.writes.push_back({ geometry, rootNode, visible, Readback::kWriteGeometry, wideBit != 0 });
		}

		/** @brief A plain entry root is visible when any counted geometry is, and unwritten while one is engine residue. */
		void JudgeEntry(Pass& a_pass, std::uint32_t a_entry)
		{
			if (a_entry >= a_pass.entries)
				return;
			auto& readback = a_pass.readback;
			const auto& decode = a_pass.decode;
			const bool counted = a_entry < decode.entryListed.size();
			const std::uint32_t listed = counted ? decode.entryListed[a_entry] : 0u, inView = counted ? decode.entryVisible[a_entry] : 0u;
			if (!listed || (counted && decode.entryResidue[a_entry])) {
				readback.entryWritten[a_entry] = Readback::kWrittenNone;
				return;
			}
			const bool visible = a_pass.cutPending || inView;
			const std::uint8_t wanted = visible ? Readback::kWrittenSet : Readback::kWrittenClear;
			const auto* candidates = a_pass.candidates;
			const std::uint32_t version = a_entry < candidates->entryVersion.size() ? candidates->entryVersion[a_entry] : 0u;
			if (!a_pass.full && readback.entryWritten[a_entry] == wanted && readback.entryWrittenVersion[a_entry] == version)
				return;
			readback.entryWritten[a_entry] = wanted;
			readback.entryWrittenVersion[a_entry] = version;
			const void* node = candidates->entryNodes[a_entry];
			a_pass.list.writes.push_back({ const_cast<void*>(node), node, visible, Readback::kWriteEntry, true });
		}

		/** @brief Visits the object slots changed since the last pass. Returns whether the pass must visit everything. */
		bool VisitChangedObjects(VisibilityDecode& a_decode, const SceneTables& a_tables, bool a_full, std::uint32_t a_cut, bool a_cutPending)
		{
			const auto& tables = a_tables;
			const std::uint32_t cut = a_cut;
			bool everything = a_full;
			// The log is invalidated whenever the slots are cleared, so the cursor can follow the log alone.
			if (!a_decode.changes.Continues(tables.changeLog, 0u)) {
				everything = true;
				a_decode.changes.Restart(0u);
			} else {
				for (const auto& change : a_decode.changes.Unread(tables.changeLog))
					a_decode.objects.Add(change.slot);
			}
			a_decode.changes.Advance(tables.changeLog);
			if (a_cutPending && a_decode.cutVisited != cut) {
				a_decode.cutVisited = cut;
				everything = true;
			}
			return everything;
		}

		/** @brief Visits the plain entries the candidates moved, with their members before and after. */
		void VisitMovedEntries(Readback& a_readback, VisibilityDecode& a_decode, const Readback::Batch& a_newest, std::uint32_t a_entries, bool& a_everything)
		{
			const EntrySpace* candidates = a_newest.candidates.get();
			const std::uint32_t entries = a_entries;
			bool& everything = a_everything;
			if (candidates != a_readback.entryCandidates) {
				a_readback.entryCandidates = candidates;
				if (!candidates || !a_decode.candidates) {
					everything = true;
				} else if (!everything) {
					std::vector<std::uint32_t> moved;
					ChangedEntriesByLog(a_decode.candidates.get(), *candidates, moved);
					const auto forget = [&](std::uint32_t a_object) {
						a_decode.objects.Add(a_object);
						if (a_object < a_readback.objectEntryGeometry.size())
							a_readback.objectEntryGeometry[a_object] = nullptr;
					};
					for (const std::uint32_t e : moved) {
						a_decode.entries.Add(e);
						if (e < a_decode.entryMembers.size())
							for (const std::uint32_t object : a_decode.entryMembers[e])
								forget(object);
						if (e < entries)
							for (const std::uint32_t g : candidates->entryGeometries[e]) {
								if (g < candidates->geometrySlot.size() && candidates->geometrySlot[g] >= 0)
									forget(static_cast<std::uint32_t>(candidates->geometrySlot[g]));
								if (const auto it = g < candidates->geometryNodes.size() ? a_decode.geometrySlot.find(candidates->geometryNodes[g]) : a_decode.geometrySlot.end();
									it != a_decode.geometrySlot.end())
									forget(it->second);
							}
					}
				}
				if (everything) {
					a_readback.objectEntry.assign(a_readback.objectEntry.size(), EntrySpace::kNone);
					a_readback.objectEntryGeometry.assign(a_readback.objectEntryGeometry.size(), nullptr);
				}
				a_decode.candidates = a_newest.candidates;
			}
		}

		/** @brief Visits the root rows the journal marked since the classes were judged. */
		void VisitMarkedRoots(VisibilityDecode& a_decode, const SceneTables& a_tables, const Api::RootListView& a_rootList, std::size_t a_roots, bool& a_everything)
		{
			bool& everything = a_everything;
			const std::size_t roots = a_roots;
			if (everything || !a_decode.rootsHeld) {
				everything = true;
			} else if (const auto* family = RootFamilyOf(a_tables)) {
				family->Journal().Take().ForEachRun(a_decode.rootEpoch, roots, [&](std::uint64_t a_first, std::uint64_t a_count) {
					for (std::uint64_t r = a_first; r < a_first + a_count; ++r)
						a_decode.roots.Add(static_cast<std::uint32_t>(r));
				});
			}
			a_decode.rootEpoch = a_rootList.contentEpoch;
			a_decode.rootsHeld = true;
		}

		void VisitExpired(VisibilityDecode& a_decode, std::uint32_t a_window)
		{
			const std::uint32_t window = a_window;
			while (!a_decode.expiries.empty() && a_decode.expiries.front().frame <= window) {
				std::pop_heap(a_decode.expiries.begin(), a_decode.expiries.end(), std::greater<>{});
				const auto expiry = a_decode.expiries.back();
				a_decode.expiries.pop_back();
				(expiry.root ? a_decode.roots : a_decode.objects).Add(expiry.slot);
			}
		}

		/** @brief Every root, object and plain entry slot, including those only the decoder still has state for. */
		void VisitEverything(VisibilityDecode& a_decode, std::size_t a_roots, std::size_t a_objects, std::uint32_t a_entries)
		{
			for (std::size_t r = 0, end = std::max(a_roots, a_decode.rootClass.size()); r < end; ++r)
				a_decode.roots.Add(static_cast<std::uint32_t>(r));
			for (std::size_t o = 0, end = std::max(a_objects, a_decode.objectRoot.size()); o < end; ++o)
				a_decode.objects.Add(static_cast<std::uint32_t>(o));
			for (std::size_t e = 0, end = std::max<std::size_t>(a_entries, a_decode.entryListed.size()); e < end; ++e)
				a_decode.entries.Add(static_cast<std::uint32_t>(e));
		}

		/** @brief Logs the decode line every 300 passes (CS_DCLF_STATS) and resets its counters. */
		void ReportDecode(VisibilityDecode& a_decode)
		{
			if (++a_decode.passes >= 300) {
				if (DCLF::Diagnostics::Observe().stats)
					logger::info("[DCLF] accumulated writes decode (A5): {} passes, {:.1f} us preparing ({:.2f} us a pass), {} slots visited ({:.1f} a pass), {} whole",
						a_decode.passes, double(a_decode.prepareNs) / 1000.0, double(a_decode.prepareNs) / 1000.0 / double(a_decode.passes), a_decode.visits,
						double(a_decode.visits) / double(a_decode.passes), a_decode.wholePasses);
				a_decode.passes = a_decode.prepareNs = a_decode.visits = a_decode.wholePasses = 0;
			}
		}

		/** @brief The kAccumulated writes that differ from the last ask, or all of them on a full write. Null when there is nothing to write.
		 * A slot is visible if in view in either of the last two decoded frames, if it has no verdict yet, or during an unanswered camera cut. */
		Readback::Writes* PrepareWrites(Readback& a_readback, VisibilityDecode& a_decode, const Readback::Batch& a_newest, bool a_reset)
		{
			DCLF_ZONE("CS.DCLF.VisibilityPrepare");
			const auto start = std::chrono::steady_clock::now();
			const auto& tables = *a_newest.tables;
			const std::uint32_t cut = a_readback.cutFrame.load(std::memory_order_acquire);
			const bool cutPending = cut && a_readback.decodedFrame < cut;
			// The first batch at or after a cut rewrites everything. The main thread set every root at the cut and held back older clears.
			const bool cutAnswered = cut && !cutPending && a_readback.cutAnswered != cut;
			const bool full = a_reset || cutAnswered || a_readback.refreshWanted.exchange(false, std::memory_order_acq_rel);
			if (cutAnswered)
				a_readback.cutAnswered = cut;
			const auto rootList = Extensions::RootListOf(tables);
			const std::size_t roots = rootList.nodes.size(), objects = tables.objectGeometry.size();
			if (a_readback.rootWritten.size() < roots) {
				a_readback.rootWritten.resize(roots, Readback::kWrittenNone);
				a_readback.rootWrittenGeneration.resize(roots, 0u);
				a_readback.rootWrittenWide.resize(roots, 0u);
			}
			if (a_readback.objectWritten.size() < objects) {
				a_readback.objectWritten.resize(objects, Readback::kWrittenNone);
				a_readback.objectWrittenGeometry.resize(objects, nullptr);
				a_readback.objectWrittenWide.resize(objects, 0u);
			}
			const EntrySpace* candidates = a_newest.candidates.get();
			const std::uint32_t entries = candidates ? candidates->Capacity() : 0u;
			++a_decode.serial;
			bool everything = VisitChangedObjects(a_decode, tables, full, cut, cutPending);
			VisitMovedEntries(a_readback, a_decode, a_newest, entries, everything);
			if (a_readback.objectEntry.size() < objects) {
				a_readback.objectEntry.resize(objects, EntrySpace::kNone);
				a_readback.objectEntryGeometry.resize(objects, nullptr);
			}
			if (a_readback.entryWritten.size() < entries) {
				a_readback.entryWritten.resize(entries, Readback::kWrittenNone);
				a_readback.entryWrittenVersion.resize(entries, 0u);
			}
			VisitMarkedRoots(a_decode, tables, rootList, roots, everything);
			const std::uint32_t window = a_readback.previousDecodedFrame;
			VisitExpired(a_decode, window);
			if (everything)
				VisitEverything(a_decode, roots, objects, entries);
			auto* list = new Readback::Writes();
			list->frame = a_newest.frame;
			list->full = full;
			Pass pass{ a_readback, a_decode, tables, rootList, candidates, entries, roots, objects, window, cutPending, full, *list };
			// Roots first, since objects take their class. Objects next, since entries count their shares.
			for (const std::uint32_t r : a_decode.roots.list)
				JudgeRoot(pass, r);
			for (std::size_t k = 0; k < a_decode.objects.list.size(); ++k)
				JudgeObject(pass, a_decode.objects.list[k]);
			for (const std::uint32_t e : a_decode.entries.list)
				JudgeEntry(pass, e);
			a_decode.visits += a_decode.roots.Size() + a_decode.objects.Size() + a_decode.entries.Size();
			a_decode.wholePasses += everything ? 1 : 0;
			a_decode.roots.Clear();
			a_decode.objects.Clear();
			a_decode.entries.Clear();
			a_decode.prepareNs += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
			ReportDecode(a_decode);
			if (list->writes.empty()) {
				delete list;
				return nullptr;
			}
			a_readback.fullWrites.fetch_add(full ? 1 : 0, std::memory_order_relaxed);
			list->tables = a_newest.tables;
			list->publication = a_newest.publication;
			list->retirement = a_newest.retirement;
			if (candidates)
				list->candidates = a_newest.candidates;
			return list;
		}

		using Engine::kFlagAccumulated;
		using Engine::kFlagHidden;
		using Engine::kObjectFlags;
		using Engine::FlagsOf;

		/** @brief Main thread. Sets or clears one node's kAccumulated atomically, skipping the write when it is already right. */
		void Store(Readback& a_readback, void* a_node, bool a_set, bool a_wide = false)
		{
			std::atomic_ref<std::uint32_t> flags(*reinterpret_cast<std::uint32_t*>(static_cast<std::byte*>(a_node) + kObjectFlags));
			if (((flags.load(std::memory_order_relaxed) & kFlagAccumulated) != 0) == a_set) {
				(a_wide ? a_readback.wideUnchanged : a_readback.writesUnchanged).fetch_add(1, std::memory_order_relaxed);
				return;
			}
			if (a_set) {
				flags.fetch_or(kFlagAccumulated, std::memory_order_relaxed);
				(a_wide ? a_readback.wideSet : a_readback.writesSet).fetch_add(1, std::memory_order_relaxed);
			} else {
				flags.fetch_and(~kFlagAccumulated, std::memory_order_relaxed);
				(a_wide ? a_readback.wideCleared : a_readback.writesCleared).fetch_add(1, std::memory_order_relaxed);
			}
		}

		/** @brief Main thread. Sets kAccumulated on the nodes between a visible geometry and its root, since receivers test every level.
		 * Set only, as a stale bit above an out-of-view geometry is harmless. Written only if the chain reaches the root. */
		void SetChain(Readback& a_readback, RE::NiAVObject* a_geometry, const void* a_root)
		{
			auto& chain = a_readback.chain;
			chain.clear();
			RE::NiAVObject* node = a_geometry->parent;
			for (; node && node != a_root; node = node->parent)
				chain.push_back(node);
			if (!node) {
				a_readback.wideNoChain.fetch_add(1, std::memory_order_relaxed);
				if (a_readback.wideNoChainFirst.size() < 300) {
					const auto* root = static_cast<const RE::NiAVObject*>(a_root);
					const auto* top = chain.empty() ? a_geometry : chain.back();
					a_readback.wideNoChainFirst += fmt::format("{}'{}' under '{}' (top '{}')", a_readback.wideNoChainFirst.empty() ? "" : ", ",
						a_geometry->name.c_str() ? a_geometry->name.c_str() : "?", root && root->name.c_str() ? root->name.c_str() : "?",
						top->name.c_str() ? top->name.c_str() : "?");
				}
				return;
			}
			for (auto* between : chain) {
				std::atomic_ref<std::uint32_t> flags(*reinterpret_cast<std::uint32_t*>(reinterpret_cast<std::byte*>(between) + kObjectFlags));
				if (!(flags.load(std::memory_order_relaxed) & kFlagAccumulated)) {
					flags.fetch_or(kFlagAccumulated, std::memory_order_relaxed);
					a_readback.wideNodesSet.fetch_add(1, std::memory_order_relaxed);
				}
			}
		}

		/** @brief Main thread. Sets kAccumulated on the object root's non-hidden children, as DrawWorld_BuildSceneLists does each frame. */
		void CellRoots(Readback& a_readback)
		{
			const auto* shaderState = CS_ENGINE_READ(ShaderManagerState, CapturePoint, globals::game::smState);
			const auto* sceneNode = shaderState ? shaderState->shadowSceneNode[0] : nullptr;
			if (!sceneNode)
				return;
			auto* root = Engine::ObjectRoot(*sceneNode);
			auto* objectRoot = root ? root->AsNode() : nullptr;
			if (!objectRoot || Engine::IsHidden(objectRoot))
				return;
			// Matches DrawWorld_BuildSceneLists (AE 0x14064bc20). In an exterior it sets every non-hidden child from the third on.
			// Children 0 and 1 are list entries whose bit the list cull owns. In an interior only the cell's 3D is a cell root.
			const auto* tes = CS_ENGINE_READ(TES, CapturePoint, RE::TES::GetSingleton());
			auto* interior = tes ? tes->interiorCell : nullptr;
			const auto* loaded = interior ? interior->GetRuntimeData().loadedData : nullptr;
			const RE::NiAVObject* interior3D = loaded ? loaded->cell3D.get() : nullptr;
			std::uint32_t index = 0;
			for (const auto& child : Engine::Children(*objectRoot)) {
				const bool container = interior ? child.get() != interior3D : index < 2;
				++index;
				auto* node = child ? child->AsNode() : nullptr;
				if (!node || node->GetFlags().any(RE::NiAVObject::Flag::kHidden))
					continue;
				if (!container)
					a_readback.cellRootsSeen.fetch_add(1, std::memory_order_relaxed);
				std::atomic_ref<std::uint32_t> flags(*reinterpret_cast<std::uint32_t*>(reinterpret_cast<std::byte*>(node) + kObjectFlags));
				if (flags.load(std::memory_order_relaxed) & kFlagAccumulated)
					continue;
				flags.fetch_or(kFlagAccumulated, std::memory_order_relaxed);
				a_readback.cellRootsSet.fetch_add(1, std::memory_order_relaxed);
			}
		}

		/** @brief Render thread. Frees a decoded batch and its tables. */
		void Release(Readback::Batch* a_batch)
		{
			delete a_batch;
		}

		// For the fade track's report: armed regions harvested, and those whose copy was not found.
		std::atomic<std::uint64_t> harvestedRegions{ 0 }, unreadRegions{ 0 };

		/** @brief Render thread, at a region's depth commit. Copies the region's last events into a batch if its copy was found.
		 * That run's lease retired, and the next one is not submitted yet. */
		void Harvest(Readback& a_readback, const org::RunReadback::ListRead& a_read)
		{
			if (a_read.region >= a_readback.armed.size())
				return;
			auto& armed = a_readback.armed[a_read.region];
			if (!armed.armed)
				return;
			armed.armed = false;
			(a_read.words ? harvestedRegions : unreadRegions).fetch_add(1, std::memory_order_relaxed);
			// Events past the list's end are appended again next frame, and the list grows.
			if (a_read.words) {
				auto* batch = new Readback::Batch();
				batch->frame = armed.frame;
				batch->resetEpoch = armed.resetEpoch;
				batch->tables = std::move(armed.tables);
				batch->publication = armed.publication;
				batch->retirement = std::move(armed.retirement);
				batch->candidates = std::move(armed.candidates);
				batch->complete = a_read.count <= a_read.capacity;
				const auto* list = reinterpret_cast<const VisibilityEvent*>(a_read.words + kVisibilityEventHeaderWords);
				batch->events.assign(list, list + std::min(a_read.count, a_read.capacity));
				a_readback.pending.push_back(batch);
				return;
			}
			// No readback ran for that frame, so the GPU reports its changes next frame.
			armed.tables.reset();
			armed.candidates.reset();
			armed.retirement.reset();
		}
	}

	// The fade track. Its state is the decode task's (one at a time); the counts are atomics any thread reports.
	namespace Draws::FadeTrack
	{
		namespace
		{
			std::atomic<bool> enabled{ false };
			std::atomic<std::uint32_t> epoch{ 0 };  // a start's number, so the decoder begins again

			// A find's kind. Flicker kinds count as flicker; the others describe what the track saw.
			enum Kind : std::uint8_t
			{
				kLost,        // a root drawn from FadeStateCS's state fell back to its seed or row
				kJump,        // a drawn fade moved further in a frame than its fade time allows (and a quarter at least), to between 0 and 1, not
				              // continuing its last step's direction from the same source
				kTurn,        // a drawn fade went down and back up, or up and back down, by a tenth or more within four frames
				kDrop,        // an object stopped showing for at most three frames
				kFlash,       // an object showed for at most three frames
				kSnapIn,      // info: a drawn fade went straight to 1 from below 0.75
				kSnapOut,     // info: a drawn fade went straight to 0 from above 0.25
				kFadeIn,      // info: a fade from below 0.1 that reached 1 in steps
				kKinds
			};
			constexpr std::array<const char*, kKinds> kKindNames{ "state lost", "fade jump", "fade turned back", "object dropped", "object flashed",
				"snapped in", "snapped out", "faded in" };
			constexpr std::uint32_t kFlickerKinds = 5;
			std::array<std::atomic<std::uint64_t>, kKinds> found{};
			// Drops and flashes whose frames between were out of the frustum, not hidden by a fade (the camera's edge).
			std::atomic<std::uint64_t> edgeDrops{ 0 }, edgeFlashes{ 0 };
			std::atomic<std::uint64_t> batches{ 0 }, unmarked{ 0 };
			std::atomic<std::uint64_t> frames{ 0 }, gaps{ 0 }, incomplete{ 0 }, rootEvents{ 0 }, objectEvents{ 0 }, countless{ 0 }, listings{ 0 };
			std::atomic<std::uint32_t> firstFrame{ 0 }, lastFrame{ 0 };
			std::mutex logMutex;
			std::array<std::uint32_t, kKinds> logged{};  // under logMutex, per kind
			constexpr std::uint32_t kLogLimit = 25;
			// Decode task. Roots whose state was lost in the frame being taken, logged as one line per frame.
			std::uint32_t lostFrame = 0, lostCount = 0;
			std::string lostFirst;
			float frameStep = 0.25f;  // decode task: the most a fade may move in the frame being taken

			struct Sample
			{
				std::uint32_t frame = 0;
				float fade = 0.0f;
			};
			struct RootTrack
			{
				std::uint32_t generation = 0;
				std::uint32_t word = 0;
				bool seen = false;
				bool fadingIn = false;  // started below 0.1 and has not reached 1
				std::array<Sample, 6> history{};  // the last fades, newest last
				std::uint32_t samples = 0;
				std::uint32_t listedFrame = 0;  // the frame of the listing's first event
				std::uint32_t firstWord = 0, firstFrame = 0;  // the listing's first sample
			};
			struct ObjectTrack
			{
				const void* geometry = nullptr;
				std::uint32_t bits = 0;
				std::uint32_t since = 0;  // the frame bits took their value
				std::uint32_t previousBits = 0, previousSince = 0;
				bool seen = false;
				// The fade root at the last event and the one before: its slot, generation and node.
				std::uint32_t root = 0xFFFFFFFFu, rootGeneration = 0, previousRoot = 0xFFFFFFFFu, previousRootGeneration = 0;
				const void* rootNode = nullptr;
				const void* previousRootNode = nullptr;
			};
			struct State
			{
				std::uint32_t epoch = ~0u;
				std::uint32_t frame = 0;
				std::vector<RootTrack> roots;
				std::vector<ObjectTrack> objects;
			};
			State state;  // decode task only

			float FadeOf(std::uint32_t a_word) { return static_cast<float>(a_word & 0xFFFFu) / 65535.0f; }
			std::uint32_t SourceOf(std::uint32_t a_word) { return (a_word >> kTrackSourceShift) & 3u; }

			/** @brief The name and reference of a root's node, read while the batch's tables hold it. */
			std::string RootName(const void* a_node)
			{
				if (!a_node)
					return "(none)";
				const auto* node = static_cast<const RE::NiAVObject*>(a_node);
				const auto* reference = node->GetUserData();
				return fmt::format("'{}' ref {:08X}", node->name.c_str(), reference ? reference->GetFormID() : 0u);
			}

			void Found(Kind a_kind, std::uint32_t a_frame, const std::function<std::string()>& a_what)
			{
				found[a_kind].fetch_add(1, std::memory_order_relaxed);
				if (a_kind >= kFlickerKinds)
					return;
				std::scoped_lock lock(logMutex);
				if (logged[a_kind] >= kLogLimit)
					return;
				++logged[a_kind];
				logger::info("[DCLF] fade track: {} at frame {}: {}", kKindNames[a_kind], a_frame, a_what());
			}

			/** @brief Logs the roots whose state was lost in the last frame taken, as one line. */
			void FlushLost()
			{
				if (lostCount) {
					std::scoped_lock lock(logMutex);
					if (logged[kLost]++ < kLogLimit)
						logger::info("[DCLF] fade track: state lost at frame {}: {} roots, {}", lostFrame, lostCount, lostFirst);
				}
				lostCount = 0;
				lostFirst.clear();
			}

			/** @brief A root's track word as text. */
			std::string WordText(std::uint32_t a_word)
			{
				return fmt::format("{:.3f} from its {}{}{}{}", FadeOf(a_word), std::array{ "?", "state", "seed", "row" }[SourceOf(a_word)],
					(a_word & kTrackInView) ? " in view" : "", (a_word & kTrackServiced) ? " serviced" : "", (a_word & kTrackDrawn) ? " drawn" : "");
			}

			void TakeRoot(const VisibilityEvent& a_event, std::uint32_t a_frame, const Api::RootListView& a_roots)
			{
				auto& roots = state.roots;
				if (roots.size() <= a_event.slot)
					roots.resize(a_event.slot + 1);
				auto& root = roots[a_event.slot];
				if (!root.seen || root.generation != a_event.generation) {
					root = RootTrack{};
					root.seen = true;
					root.generation = a_event.generation;
					root.listedFrame = a_frame;
					listings.fetch_add(1, std::memory_order_relaxed);
				}
				const std::uint32_t word = a_event.bits;
				const float fade = FadeOf(word);
				const auto node = [&] { return RootName(a_roots.NodeOf(a_event.slot)); };
				if (root.samples) {
					const float before = root.history.back().fade;
					const std::uint32_t was = root.word;
					if (SourceOf(was) == 1u && SourceOf(word) != 1u) {
						found[kLost].fetch_add(1, std::memory_order_relaxed);
						if (lostFrame != a_frame)
							FlushLost(), lostFrame = a_frame;
						if (++lostCount <= 3)
							lostFirst += fmt::format("{}root {} gen {} {} from its {} at {:.3f}, was {:.3f}", lostFirst.empty() ? "" : "; ", a_event.slot, a_event.generation,
								node(), SourceOf(word) == 2u ? "seed" : "row", fade, before);
					}
					// Over the frames since the last sample: a frame the track missed still stepped the fade.
					// A fade already moving the same way from the same source only went faster (a hitch's longer step), so it is no jump.
					const float change = fade - before;
					const bool continued = root.samples >= 2 && SourceOf(was) == SourceOf(word) &&
					                       (before - root.history[root.history.size() - 2].fade) * change > 0.0f;
					// A listing's first stepped state after a seed or row read as faded out (BuildDrawsCS's SeedState) is where its fade
					// starts, not a jump of a drawn fade.
					const bool started = SourceOf(was) != 1u && SourceOf(word) == 1u && before <= 0.0f;
					if (!continued && std::abs(change) > frameStep * static_cast<float>(std::max(1u, a_frame - root.history.back().frame))) {
						if (fade >= 1.0f)
							Found(kSnapIn, a_frame, {});
						else if (fade <= 0.0f)
							Found(kSnapOut, a_frame, {});
						else if (!started)
							Found(kJump, a_frame, [&] {
								return fmt::format("root {} gen {} {} {} -> {}, listed {} frames ago", a_event.slot, a_event.generation, node(), WordText(was), WordText(word),
									a_frame - root.listedFrame);
							});
					}
					// Back within four frames of a fade a tenth away, with each step faster than a fade's.
					for (std::uint32_t k = 2; k <= std::min<std::uint32_t>(root.samples, static_cast<std::uint32_t>(root.history.size())); ++k) {
						const auto& start = root.history[root.history.size() - k];
						const auto& turn = root.history[root.history.size() - k + 1];
						if (a_frame - start.frame > 4u)
							continue;
						const float out = turn.fade - start.fade, back = fade - turn.fade;
						if (std::abs(out) >= 0.1f && std::abs(back) >= 0.1f && (out > 0.0f) != (back > 0.0f) && std::abs(fade - start.fade) < 0.05f) {
							Found(kTurn, a_frame, [&] {
								return fmt::format("root {} gen {} {} {:.3f} at {} -> {:.3f} at {} -> {:.3f}", a_event.slot, a_event.generation, node(), start.fade, start.frame,
									turn.fade, turn.frame, fade);
							});
							break;
						}
					}
					if (root.fadingIn && fade >= 1.0f && SourceOf(word) == 1u) {
						root.fadingIn = false;
						Found(kFadeIn, a_frame, {});
					}
				}
				if (fade < 0.1f && SourceOf(word) == 1u)
					root.fadingIn = true;
				std::rotate(root.history.begin(), root.history.begin() + 1, root.history.end());
				root.history.back() = { a_frame, fade };
				if (!root.samples)
					root.firstWord = word, root.firstFrame = a_frame;
				++root.samples;
				root.word = word;
			}

			void TakeObject(const VisibilityEvent& a_event, std::uint32_t a_frame, const SceneTables& a_tables)
			{
				if (a_event.slot >= a_tables.objects.size())
					return;
				const void* geometry = a_tables.objectGeometry[a_event.slot];
				auto& objects = state.objects;
				if (objects.size() <= a_event.slot)
					objects.resize(a_event.slot + 1);
				auto& object = objects[a_event.slot];
				// A new occupant starts again.
				if (!object.seen || object.geometry != geometry) {
					object = ObjectTrack{};
					object.seen = true;
					object.geometry = geometry;
				}
				// Drawn at a fade under 1/64 does not show, so it counts as hidden by its fade.
				std::uint32_t bits = a_event.bits & (kVisibilityBitVisible | kVisibilityBitFadeHidden);
				if (bits & kVisibilityBitVisible) {
					const std::uint32_t root = Extensions::RootListOf(a_tables).RootOf(a_event.slot);
					if (root != kNoFadeRoot && root < state.roots.size() && state.roots[root].seen && (state.roots[root].word & 0xFFFFu) < 1024u)
						bits = kVisibilityBitFadeHidden;
				}
				const bool visible = (bits & kVisibilityBitVisible) != 0;
				const bool wasVisible = (object.bits & kVisibilityBitVisible) != 0;
				const bool before = (object.previousBits & kVisibilityBitVisible) != 0;
				// The middle state held at most three frames, between two of the other, and the slot had its occupant throughout.
				if (geometry && object.since && object.previousSince && a_frame - object.since <= 3u && visible == before && visible != wasVisible) {
					// The camera's edge: a drop out of the frustum, not hidden by a fade, or a flash that ends out of the frustum.
					const bool edge = visible ? object.bits == 0u : bits == 0u;
					const auto describe = [&] {
						const auto roots = Extensions::RootListOf(a_tables);
						const std::uint32_t root = roots.RootOf(a_event.slot);
						const auto* track = root < state.roots.size() && state.roots[root].seen ? &state.roots[root] : nullptr;
						const void* rootNode = root != kNoFadeRoot ? roots.NodeOf(root) : nullptr;
						return fmt::format(
							"object {} ({:x}) {} for {} frames from frame {} ({} -> {} -> {}), root {} gen {} {} ({}), its fade {} (listing seen {} frames ago); "
							"before: root {} gen {} {} ({})",
							a_event.slot, reinterpret_cast<std::uintptr_t>(geometry), visible ? "hidden" : "drawn", a_frame - object.since, object.since,
							object.previousBits, object.bits, bits, root, track ? track->generation : 0u, rootNode ? RootName(rootNode) : std::string("(none)"), rootNode,
							track ? fmt::format("{} (first {} at frame {})", WordText(track->word), WordText(track->firstWord), track->firstFrame) : std::string("not tracked"),
							track ? a_frame - track->listedFrame : 0u, object.previousRoot, object.previousRootGeneration,
							object.previousRootNode ? RootName(object.previousRootNode) : std::string("(none)"), object.previousRootNode);
					};
					if (edge)
						(visible ? edgeDrops : edgeFlashes).fetch_add(1, std::memory_order_relaxed);
					else
						Found(visible ? kDrop : kFlash, a_frame, describe);
				}
				object.previousBits = object.bits;
				object.previousSince = object.since;
				object.bits = bits;
				object.since = a_frame;
				{
					object.previousRoot = object.root;
					object.previousRootGeneration = object.rootGeneration;
					object.previousRootNode = object.rootNode;
					const auto roots = Extensions::RootListOf(a_tables);
					object.root = roots.RootOf(a_event.slot);
					object.rootNode = object.root != kNoFadeRoot ? roots.NodeOf(object.root) : nullptr;
					object.rootGeneration = object.root != kNoFadeRoot && object.root < state.roots.size() ? state.roots[object.root].generation : 0u;
				}
			}
		}

		void Enable(bool a_on)
		{
			if (a_on && !enabled.load(std::memory_order_acquire)) {
				for (auto& count : found)
					count.store(0, std::memory_order_relaxed);
				for (auto* count : { &batches, &unmarked, &edgeDrops, &edgeFlashes, &frames, &gaps, &incomplete, &rootEvents, &objectEvents, &countless, &listings })
					count->store(0, std::memory_order_relaxed);
				firstFrame.store(0, std::memory_order_relaxed);
				{
					std::scoped_lock lock(logMutex);
					logged = {};
				}
				epoch.fetch_add(1, std::memory_order_acq_rel);
			}
			enabled.store(a_on, std::memory_order_release);
			logger::info("[DCLF] fade track {}", a_on ? "on" : "off");
		}

		bool Enabled() { return enabled.load(std::memory_order_acquire); }

		void Report()
		{
			std::uint64_t flicker = 0;
			std::string kinds;
			for (std::uint32_t k = 0; k < kKinds; ++k) {
				const auto count = found[k].load(std::memory_order_relaxed);
				if (k < kFlickerKinds)
					flicker += count;
				kinds += fmt::format("{}{} {}", kinds.empty() ? "" : ", ", count, kKindNames[k]);
			}
			logger::info("[DCLF] fade track: {} flicker over {} frames ({} to {}): {}; {} drops and {} flashes at the frustum's edge; {} root listings, {} root and {} object events, "
						 "{} scene steps with no batch (no render, or none read), {} lists overflowed, {} frames with no roots stepped; {} batches taken, {} without a frame mark, {} regions harvested, {} unread",
				flicker, frames.load(std::memory_order_relaxed), firstFrame.load(std::memory_order_relaxed), lastFrame.load(std::memory_order_relaxed), kinds,
				edgeDrops.load(std::memory_order_relaxed), edgeFlashes.load(std::memory_order_relaxed), listings.load(std::memory_order_relaxed),
				rootEvents.load(std::memory_order_relaxed), objectEvents.load(std::memory_order_relaxed), gaps.load(std::memory_order_relaxed),
				incomplete.load(std::memory_order_relaxed), countless.load(std::memory_order_relaxed), batches.load(std::memory_order_relaxed),
				unmarked.load(std::memory_order_relaxed), harvestedRegions.load(std::memory_order_relaxed), unreadRegions.load(std::memory_order_relaxed));
		}

		/** @brief Decode task. Follows one batch's roots and objects. Batches come in frame order. */
		void Take(const VisibilityReadback::Batch& a_batch)
		{
			if (const auto now = epoch.load(std::memory_order_acquire); state.epoch != now) {
				state = State{};
				state.epoch = now;
			}
			const std::uint32_t frame = a_batch.frame;
			const bool marked = std::any_of(a_batch.events.begin(), a_batch.events.end(), [](const auto& e) { return e.kind == kVisibilityKindFrame; });
			batches.fetch_add(1, std::memory_order_relaxed);
			if (!marked) {
				unmarked.fetch_add(1, std::memory_order_relaxed);
				return;
			}
			if (state.frame && frame > state.frame + 1)
				gaps.fetch_add(frame - state.frame - 1, std::memory_order_relaxed);
			if (!state.frame)
				firstFrame.store(frame, std::memory_order_relaxed);
			state.frame = frame;
			lastFrame.store(frame, std::memory_order_relaxed);
			frames.fetch_add(1, std::memory_order_relaxed);
			if (!a_batch.complete)
				incomplete.fetch_add(1, std::memory_order_relaxed);
			const auto roots = Extensions::RootListOf(*a_batch.tables);
			// The frame's roots first, so an object is judged by its root's fade of the same frame.
			for (const auto& event : a_batch.events)
				if (event.kind == kVisibilityKindFrame) {
					if (event.bits == 0)
						countless.fetch_add(1, std::memory_order_relaxed);
					// Twice a full fade's step over the frame's time, and never under a quarter.
					const float dt = std::bit_cast<float>(event.slot), fadeTime = std::bit_cast<float>(event.generation);
					frameStep = fadeTime > 0.0f && dt > 0.0f ? std::max(0.25f, 2.0f * dt / fadeTime) : 0.25f;
				}
			for (const auto& event : a_batch.events)
				if (event.kind == kVisibilityKindRootFade) {
					rootEvents.fetch_add(1, std::memory_order_relaxed);
					TakeRoot(event, frame, roots);
				}
			for (const auto& event : a_batch.events)
				if (event.kind == kVisibilityKindObject) {
					objectEvents.fetch_add(1, std::memory_order_relaxed);
					TakeObject(event, frame, *a_batch.tables);
				}
			FlushLost();
			if (frames.load(std::memory_order_relaxed) % 1800 == 0)
				Report();
		}
	}

	namespace
	{
		/** @brief Render thread. Releases the last task's decoded batches. */
		void ReleaseDecoded(Readback& a_readback)
		{
			auto* batch = a_readback.decoded.TakeAll();
			while (batch) {
				auto* following = batch->next;
				Release(batch);
				batch = following;
			}
		}

		/** @brief Render thread. Hands the harvested batches to one decode task on DCLF's executor. Only one runs at a time. */
		void Dispatch(const std::shared_ptr<Readback>& a_readback)
		{
			auto& readback = *a_readback;
			if (bool idle = false; !readback.running.compare_exchange_strong(idle, true, std::memory_order_acq_rel)) {
				readback.busy.fetch_add(1, std::memory_order_relaxed);
				return;
			}
			if (readback.pending.empty()) {
				readback.running.store(false, std::memory_order_release);
				readback.running.notify_all();
				return;
			}
			auto batches = std::exchange(readback.pending, {});
			std::stable_sort(batches.begin(), batches.end(), [](const auto* a_a, const auto* a_b) { return a_a->frame < a_b->frame; });
			auto decode = [readback = a_readback, batches = std::move(batches)] {
				DCLF_ZONE("CS.DCLF.VisibilityDecode");
				auto& state = DecodeOf(*readback);
				const auto start = std::chrono::steady_clock::now();
				bool reset = false;
				for (auto* batch : batches) {
					reset = Apply(*readback, state, *batch) || reset;
					if (FadeTrack::Enabled())
						FadeTrack::Take(*batch);
				}
				if (auto* writes = PrepareWrites(*readback, state, *batches.back(), reset))
					readback->writes.Push(writes);
				// Back to the render thread, which releases their tables.
				for (auto* batch : batches)
					readback->decoded.Push(batch);
				readback->decodeNs.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count()),
					std::memory_order_relaxed);
				readback->running.store(false, std::memory_order_release);
				readback->running.notify_all();
			};
			if (!::RenderGraph::Frame::SharedExecutor().Dispatch(SceneScheduler::Scope(), ::RenderGraph::Frame::Executor::Preparation, org::async::TaskDispatch::Cpu, "visibility decode",
					[decode = std::move(decode)](const auto&) { decode(); }))
				::RenderGraph::Fatal("Drawcall Limit Fix", "the visibility decode was refused by DCLF's executor");
		}
	}

	void IndirectDraws::Impl::ArmVisibilityReadback(SceneBuffers& a_scene, CommitUploads& a_uploads)
	{
		if (!a_scene.visibilityReadback || !a_scene.visibilityReadback->list || !a_scene.visibilityEvents)
			return;
		auto& readback = *a_scene.visibilityReadback;
		auto* host = RenderGraphRuntime::Get().Host();
		if (!host)
			return;
		// Reads the run's region, whose last copy is done because the lease retired, and stamps this run.
		const std::size_t harvested = readback.pending.size();
		const auto commit = readback.list->CommitList(org::host::CurrentRun(*host), [&](const org::RunReadback::ListRead& a_read) { Harvest(readback, a_read); });
		const std::uint32_t frameSlot = commit.region;
		if (frameSlot >= readback.armed.size())
			return;
		// A reported-words version the decoder has not followed is zero-filled from growth. Only one of the two may be new, so both start again.
		auto& followed = a_scene.visibilityReportedFollowed;
		const auto &roots = Adopted().Of(a_scene.visibilityRootReported), &objects = Adopted().Of(a_scene.visibilityObjectReported);
		if (!followed[0].Holds(roots) || !followed[1].Holds(objects)) {
			followed[0].Filled(roots);
			followed[1].Filled(objects);
			++readback.resetEpoch;
		}
		// A zero count, the run's stamp, which the read matches, and the reset epoch, which the pass reads.
		const std::uint32_t header[kVisibilityEventHeaderWords]{ 0u, commit.stamp, readback.resetEpoch, 0u };
		a_uploads(a_scene.visibilityEvents, header, sizeof(header), 0);
		auto& armed = readback.armed[frameSlot];
		armed.armed = true;
		armed.frame = Scene::FrameView::Get().SceneStep();
		armed.resetEpoch = readback.resetEpoch;
		armed.tables = Scene::FrameView::Get().AcceptedTables();
		armed.publication = Scene::FrameView::Get().InstalledSequence();
		armed.retirement = Scene::FrameView::Get().InstalledRetirement();
		armed.candidates = Scene::FrameView::Get().GetEntryCandidates();
		// Decode a harvested batch now so its writes reach the next Main::Update, a frame sooner.
		if (readback.pending.size() > harvested)
			Dispatch(a_scene.visibilityReadback);
	}

	void Draws::PostCpuVisibility(VisibilityReadback::Batch* a_batch)
	{
		cpuVisibility.Push(a_batch);
	}

	void IndirectDraws::KickVisibilityReadback()
	{
		// CPU batches join the harvested ones. Without a readback they are freed here.
		for (auto* batch = cpuVisibility.TakeAll(); batch;) {
			auto* following = batch->next;
			batch->next = nullptr;
			if (impl->scene && impl->scene->visibilityReadback)
				impl->scene->visibilityReadback->pending.push_back(batch);
			else
				delete batch;
			batch = following;
		}
		if (!impl->scene || !impl->scene->visibilityReadback)
			return;
		ReleaseDecoded(*impl->scene->visibilityReadback);
		Dispatch(impl->scene->visibilityReadback);
	}

	void IndirectDraws::LeaveWorldVisibility()
	{
		if (!impl->scene || !impl->scene->visibilityReadback)
			return;
		auto& r = *impl->scene->visibilityReadback;
		// The next world gives the slots to other objects, and what the frames below reported is dropped unread.
		++r.resetEpoch;
		Direct::RestartCpuVisibility();
		for (auto& armed : r.armed)
			armed = {};
		for (auto* batch : r.pending)
			Release(batch);
		r.pending.clear();
		ReleaseDecoded(r);
		for (auto* batch = cpuVisibility.TakeAll(); batch;) {
			auto* following = batch->next;
			Release(batch);
			batch = following;
		}
	}

	void IndirectDraws::LeaveWorldWrites()
	{
		if (!impl->scene || !impl->scene->visibilityReadback)
			return;
		auto& r = *impl->scene->visibilityReadback;
		for (auto* list = r.writes.TakeInOrder(); list;) {
			auto* following = list->next;
			delete list;
			list = following;
		}
		r.writtenTables.reset();
		r.writtenRoots = {};
		r.writtenCandidates.reset();
		// The writes dropped here are wanted again in full.
		r.refreshWanted.store(true, std::memory_order_release);
	}

	void IndirectDraws::NoteCameraCut(std::uint32_t a_frame)
	{
		if (!impl->scene || !impl->scene->visibilityReadback)
			return;
		impl->scene->visibilityReadback->cutFrame.store(a_frame, std::memory_order_release);
		impl->scene->visibilityReadback->cuts.fetch_add(1, std::memory_order_relaxed);
	}

	void IndirectDraws::WriteAccumulated(const std::function<bool(const void*)>& a_owned)
	{
		if (!impl->scene || !impl->scene->visibilityReadback)
			return;
		auto& r = *impl->scene->visibilityReadback;
		const auto start = std::chrono::steady_clock::now();
		// In push order, which is frame order.
		Readback::Writes* ordered = r.writes.TakeInOrder();
		const std::uint32_t cut = r.cutFrame.load(std::memory_order_acquire);
		const bool wrote = ordered != nullptr;
		for (auto* list = ordered; list;) {
			// A batch older than the last cut applies sets only. The full write after the cut restores the clears.
			const bool beforeCut = cut && list->frame < cut;
			// Its nodes stay alive while it holds its publication's retirement node. If the publication was released anyway, which is a defect,
			// it writes nothing and asks for a full write.
			const bool alive = EngineReleases::Alive(list->publication);
			const std::uint32_t age = Scene::FrameView::Get().SceneStep() - list->frame;
			for (std::uint32_t seen = r.writeAgeMax.load(std::memory_order_relaxed); age > seen && !r.writeAgeMax.compare_exchange_weak(seen, age, std::memory_order_relaxed);) {}
			if (!alive) {
				static std::uint32_t expiredLogged = 0;
				if (expiredLogged++ < 6)
					logger::info("[DCLF] readback writes of a released publication: list publication {} (frame {}), released through {}, handed over through {}, installed {} (frame {})",
						list->publication, list->frame, EngineReleases::releasedThrough.load(), EngineReleases::pushedThrough.load(), Scene::FrameView::Get().InstalledSequence(),
						Scene::FrameView::Get().SceneStep());
				r.writesExpired.fetch_add(list->writes.size(), std::memory_order_relaxed);
				r.refreshWanted.store(true, std::memory_order_release);
			}
			static const std::vector<Readback::Writes::Write> kNoWrites;
			for (const auto& write : alive ? list->writes : kNoWrites) {
				const bool held = beforeCut && !write.set;
				if (held) {
					r.writesHeldByCut.fetch_add(1, std::memory_order_relaxed);
					continue;
				}
				Store(r, write.node, write.set, write.wide);
				if (write.kind != Readback::kWriteGeometry) {
					r.rootVerdicts.insert_or_assign(write.node, write.set);
					// An owned root with controllers, such as a water wheel or windmill: the animation gate reads this bit.
					if (const auto* root = static_cast<const RE::NiAVObject*>(write.node); !write.wide && root->GetControllers()) {
						(write.set ? r.animatedSet : r.animatedCleared).fetch_add(1, std::memory_order_relaxed);
						if (const char* name = root->name.c_str(); name && r.animatedNames.size() < 8 &&
							std::find(r.animatedNames.begin(), r.animatedNames.end(), name) == r.animatedNames.end())
							r.animatedNames.emplace_back(name);
					}
				} else if (write.set) {
					SetChain(r, static_cast<RE::NiAVObject*>(write.node), write.root);
				}
			}
			r.writeBatches.fetch_add(1, std::memory_order_relaxed);
			auto* following = list->next;
			delete list;
			list = following;
		}
		// The installed publication's tables and candidates, alive while installed. Replaced every call, so nothing older is kept past a frame.
		r.writtenTables = Scene::FrameView::Get().AcceptedTables();
		r.writtenRoots = r.writtenTables ? Extensions::RootListOf(*r.writtenTables) : Api::RootListView{};
		r.writtenCandidates = Scene::FrameView::Get().GetEntryCandidates();
		// On a new camera cut, set every listed root, its geometry and the plain entry roots visible now.
		if (cut && r.cutWritten != cut && r.writtenTables) {
			r.cutWritten = cut;
			const auto& tables = *r.writtenTables;
			const auto& rootList = r.writtenRoots;
			std::vector<std::uint8_t> written(rootList.nodes.size(), 0u);
			for (std::size_t root = 0; root < rootList.nodes.size(); ++root) {
				const void* node = rootList.nodes[root];
				if (!node || root >= rootList.rows.size())
					continue;
				const bool entryOwned = (rootList.rows[root].bits & kFadeRootEntryOwned) && a_owned(node);
				written[root] = 1;
				Store(r, const_cast<void*>(node), true, !entryOwned);
				r.rootVerdicts.insert_or_assign(node, true);
				r.cutWrites.fetch_add(1, std::memory_order_relaxed);
			}
			const auto* candidates = r.writtenCandidates.get();
			for (std::size_t o = 0; o < tables.objectGeometry.size(); ++o) {
				auto* geometry = tables.objectGeometry[o];
				if (!geometry || tables.IsLayer(static_cast<std::uint32_t>(o)))
					continue;
				const std::uint32_t root = rootList.RootOf(static_cast<std::uint32_t>(o));
				if (root < written.size() && written[root]) {
					Store(r, geometry, true, !(rootList.rows[root].bits & kFadeRootEntryOwned));
					SetChain(r, geometry, rootList.nodes[root]);
					continue;
				}
				if (root != kNoFadeRoot || !candidates)
					continue;
				const auto it = candidates->geometries.find(geometry);
				const std::uint32_t entry = it != candidates->geometries.end() && it->second < candidates->geometryEntry.size() ? candidates->geometryEntry[it->second] : EntrySpace::kNone;
				const RE::NiAVObject* entryNode = entry < candidates->entryNodes.size() ? candidates->entryNodes[entry] : nullptr;
				if (!entryNode || rootList.Contains(entryNode))
					continue;
				r.rootVerdicts.insert_or_assign(entryNode, true);
				Store(r, const_cast<RE::NiAVObject*>(entryNode), true, true);
				Store(r, geometry, true, true);
				SetChain(r, geometry, entryNode);
			}
		}
		// Every 60th write pass, forget verdicts of roots no longer listed.
		if (wrote && ++r.verdictPrunes >= 60) {
			r.verdictPrunes = 0;
			for (auto it = r.rootVerdicts.begin(); it != r.rootVerdicts.end();)
				it = (r.writtenTables && r.writtenRoots.Contains(it->first)) ||
				             (r.writtenCandidates && r.writtenCandidates->entries.contains(static_cast<const RE::NiAVObject*>(it->first))) ?
				         std::next(it) :
				         r.rootVerdicts.erase(it);
		}
		CellRoots(r);
		r.writeNs.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count()),
			std::memory_order_relaxed);
	}

	bool IndirectDraws::AccumulatedVerdict(const void* a_root) const
	{
		if (!impl->scene || !impl->scene->visibilityReadback)
			return true;
		const auto& verdicts = impl->scene->visibilityReadback->rootVerdicts;
		const auto it = verdicts.find(a_root);
		return it == verdicts.end() || it->second;
	}

	bool IndirectDraws::AccumulatedVerdictOf(const void* a_root, bool& a_visible) const
	{
		if (!impl->scene || !impl->scene->visibilityReadback)
			return false;
		const auto& r = *impl->scene->visibilityReadback;
		const auto it = r.rootVerdicts.find(a_root);
		if (it == r.rootVerdicts.end())
			return false;
		// Must still be listed, so a kept verdict for a freed node cannot answer for another at its address.
		if (!(r.writtenTables && r.writtenRoots.Contains(a_root)) &&
			!(r.writtenCandidates && r.writtenCandidates->entries.contains(static_cast<const RE::NiAVObject*>(a_root))))
			return false;
		a_visible = it->second;
		return true;
	}


}
