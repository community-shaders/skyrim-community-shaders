// VisibilityEventsCS reports main-camera visibility changes, which the render thread harvests. On CPU frames the last cull reports them
// instead. Both wake a lane that decodes them into verdicts, and Main::Update's entry writes those as kAccumulated on the roots DCLF lists
// and their geometry. See dclf-architecture.md, "What DCLF writes back to the engine".

#include "RenderGraph/Async/Lanes.h"
#include "RenderGraph/Async/Retirement.h"
#include "RenderGraph/Fatal.h"
#include "SceneRenderer/EngineAccess/Walkers.h"
#include "SceneRenderer/Render/Direct/Cull.h"
#include "SceneRenderer/Render/Internal.h"
#include "Snapshot/EngineReads.h"
#include "Utils/AtomicStats.h"
#include "Utils/Zones.h"
#include <ORGModuleServices/Async/PublishedValue.h>
#include <OpenRenderGraph/Host/HostAccess.h>
#include <bit>

namespace SceneRenderer
{
	using namespace Draws;

	namespace
	{
		using Readback = VisibilityReadback;

		// Weak, so it goes with its scene.
		org::async::PublishedValue<const std::weak_ptr<Readback>> currentReadback;

		std::shared_ptr<Readback> CurrentReadback()
		{
			const auto known = currentReadback.Load();
			return known ? known->lock() : nullptr;
		}

		void DecodePending();

		/** @brief Any thread. */
		void DropWrites(Readback& a_readback)
		{
			a_readback.writes.Drain([](Readback::Writes* a_list) { delete a_list; });
		}

		/** @brief Any thread. In one push, so that a pass takes all of a_batches or none, and never a frame before an older one of them. */
		void PostVisibility(Readback& a_readback, std::span<Readback::Batch*> a_batches)
		{
			static auto& lane = ::RenderGraph::Frame::MakeLane({ "visibility decode", ::RenderGraph::Frame::Executor::Preparation, org::async::TaskDispatch::Cpu },
				[] { DecodePending(); });
			if (a_batches.empty())
				return;
			std::ranges::sort(a_batches, std::greater{}, &Readback::Batch::frame);
			for (std::size_t i = 0; i + 1 < a_batches.size(); ++i)
				a_batches[i]->next = a_batches[i + 1];
			a_readback.inbox.PushChain(a_batches.front(), a_batches.back());
			(void)lane.Notify();
		}

		inline constexpr std::uint32_t kUnlisted = ~0u;
		// An object's share in its plain entry.
		inline constexpr std::uint8_t kShareListed = 1, kShareVisible = 2, kShareResidue = 4;

		/** @brief A pass visits only slots that can have changed and the objects those reach, except after a reset, a camera cut or a refresh. */
		struct VisibilityDecode
		{
			struct Expiry
			{
				std::uint32_t frame = 0;  // the frame it went out of view
				std::uint32_t slot = 0;
				bool root = false;
				bool operator>(const Expiry& a_other) const { return frame > a_other.frame; }
			};
			MarkedList roots, objects;
			std::vector<Expiry> expiries;  // a min-heap by frame
			LogCursor changes;             // tables.changeLog
			std::uint64_t rootEpoch = 0;   // root states' journal epoch the roots were judged at
			bool rootsHeld = false;
			std::uint32_t cutVisited = 0;                  // the cut whose pass visited everything
			std::uint32_t resetEpoch = 0;                  // the reported words' epoch the verdicts are of
			std::uint32_t startedFrame = 0;                // the frame of the batch the verdicts began again with
			std::uint32_t passedFrame = 0;                 // the newest frame a write pass was made for
			bool restarted = false;                        // the verdicts began again since that pass
			std::shared_ptr<const EntryRoots> entryRoots;  // of the last pass
			// Per root slot: its node as last judged, null when not written, and object slots.
			std::vector<const void*> rootNode;
			std::vector<std::vector<std::uint32_t>> rootMembers;
			// Per object slot: its root slot and its entry's root, with its place in each list, and its share.
			std::vector<std::uint32_t> objectRoot, objectRootAt, objectEntryAt;
			std::vector<const void*> objectEntry;
			std::vector<std::uint8_t> objectShare;
			// By their root, the entries of the objects without a fade root: the object slots, how many count as each share, and the last ask.
			struct Entry
			{
				std::vector<std::uint32_t> members;
				std::uint32_t listed = 0, visible = 0, residue = 0;
				std::uint8_t written = Readback::kWrittenNone;
				bool marked = false;
			};
			ankerl::unordered_dense::map<const void*, Entry> entries;
			std::vector<const void*> entriesMarked;
			void Mark(const void* a_root, Entry& a_entry)
			{
				if (!std::exchange(a_entry.marked, true))
					entriesMarked.push_back(a_root);
			}
		};

		/** @brief Decode lane. */
		VisibilityDecode& DecodeOf(Readback& a_readback)
		{
			if (!a_readback.decodeState)
				a_readback.decodeState = std::make_shared<VisibilityDecode>();
			return *static_cast<VisibilityDecode*>(a_readback.decodeState.get());
		}

		/** @brief A new reset epoch, whose first frame reports everything in view again. */
		void StartAgain(Readback& a_readback, VisibilityDecode& a_decode)
		{
			a_readback.roots.assign(a_readback.roots.size(), {});
			a_readback.objects.assign(a_readback.objects.size(), {});
			a_readback.rootApplied.assign(a_readback.rootApplied.size(), 0u);
			a_readback.objectApplied.assign(a_readback.objectApplied.size(), 0u);
			a_readback.decodedFrame = a_readback.previousDecodedFrame = 0;
			a_decode.expiries.clear();
		}

		/** @brief Judges a_slot again once the window reaches a_frame, when it went out of view. */
		void Expire(VisibilityDecode& a_decode, std::uint32_t a_frame, std::uint32_t a_slot, bool a_root)
		{
			a_decode.expiries.push_back({ a_frame, a_slot, a_root });
			std::push_heap(a_decode.expiries.begin(), a_decode.expiries.end(), std::greater<>{});
		}

		/** @brief Applies a batch against its frame's tables and visits each slot it touches. True when the verdicts started again. */
		bool Apply(Readback& a_readback, VisibilityDecode& a_decode, const Readback::Batch& a_batch)
		{
			const auto& tables = *a_batch.tables;
			const auto rootList = Extensions::RootListOf(tables);
			const bool reset = a_batch.reset || (a_batch.resetEpoch && a_batch.resetEpoch != a_decode.resetEpoch);
			if (reset) {
				StartAgain(a_readback, a_decode);
				a_decode.startedFrame = a_batch.frame;
			}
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
			for (const VisibilityEvent& event : a_batch.events) {
				const bool visible = (event.bits & kVisibilityBitVisible) != 0;
				if (event.kind == kVisibilityKindRoot) {
					// It must match its listing in its frame's tables and be no older than the last applied event.
					if (event.slot >= rootList.rows.size() || rootList.rows[event.slot].generation != event.generation || !rootList.nodes[event.slot] ||
						frame < a_readback.rootApplied[event.slot]) {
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
					a_decode.roots.Add(event.slot);
				} else {
					// Also for a slot whose object is gone: that event comes once, and the slot's next object starts from it.
					if (event.slot >= tables.objects.size() || frame < a_readback.objectApplied[event.slot]) {
						continue;
					}
					a_readback.objectApplied[event.slot] = frame;
					auto& object = a_readback.objects[event.slot];
					if (object.visible && !visible) {
						object.outFrame = frame;
						Expire(a_decode, frame, event.slot, false);
					}
					object.visible = visible;
					a_decode.objects.Add(event.slot);
				}
			}
			if (frame > a_readback.decodedFrame) {
				a_readback.previousDecodedFrame = a_readback.decodedFrame;
				a_readback.decodedFrame = frame;
			}
			return reset;
		}

		struct Pass
		{
			Readback& readback;
			VisibilityDecode& decode;
			const SceneTables& tables;
			const Api::RootListView& rootList;
			const EntryRoots* entryRoots;
			std::size_t roots, objects;
			std::uint32_t window;  // the older of the last two decoded frames
			bool cutPending, full;
			Readback::Writes& list;
		};

		/** @brief a_at holds each slot's place in its owner's list. */
		void Unlist(std::vector<std::uint32_t>& a_list, std::vector<std::uint32_t>& a_at, std::uint32_t a_slot)
		{
			const std::uint32_t at = a_at[a_slot];
			a_list[at] = a_list.back();
			a_at[a_list[at]] = at;
			a_list.pop_back();
		}

		void List(std::vector<std::uint32_t>& a_list, std::vector<std::uint32_t>& a_at, std::uint32_t a_slot)
		{
			a_at[a_slot] = static_cast<std::uint32_t>(a_list.size());
			a_list.push_back(a_slot);
		}

		void SizeRoots(VisibilityDecode& a_decode, std::size_t a_count)
		{
			if (a_decode.rootNode.size() >= a_count)
				return;
			a_decode.rootNode.resize(a_count, nullptr);
			a_decode.rootMembers.resize(a_count);
		}

		void SizeObjects(VisibilityDecode& a_decode, std::size_t a_count)
		{
			if (a_decode.objectRoot.size() >= a_count)
				return;
			a_decode.objectRoot.resize(a_count, kUnlisted);
			a_decode.objectRootAt.resize(a_count, 0u);
			a_decode.objectEntry.resize(a_count, nullptr);
			a_decode.objectEntryAt.resize(a_count, 0u);
			a_decode.objectShare.resize(a_count, 0u);
		}

		/** @brief The entry is visited when its counts move. */
		void Share(VisibilityDecode& a_decode, std::uint32_t a_object, std::uint8_t a_share)
		{
			const std::uint8_t previous = a_decode.objectShare[a_object];
			if (previous == a_share)
				return;
			a_decode.objectShare[a_object] = a_share;
			const void* root = a_decode.objectEntry[a_object];
			if (!root)
				return;
			auto& entry = a_decode.entries.find(root)->second;
			const auto count = [&](std::uint8_t a_bits, bool a_add) {
				const auto step = [&](std::uint32_t& a_counter) { a_counter = a_add ? a_counter + 1 : a_counter - 1; };
				if (a_bits & kShareListed)
					step(entry.listed);
				if (a_bits & kShareVisible)
					step(entry.visible);
				if (a_bits & kShareResidue)
					step(entry.residue);
			};
			count(previous, false);
			count(a_share, true);
			a_decode.Mark(root, entry);
		}

		/** @brief The objects under an entry are judged again. */
		void VisitEntry(VisibilityDecode& a_decode, const void* a_root)
		{
			if (const auto it = a_decode.entries.find(a_root); it != a_decode.entries.end())
				for (const std::uint32_t object : it->second.members)
					a_decode.objects.Add(object);
		}

		/** @brief A changed node visits the objects under it. */
		void JudgeRoot(Pass& a_pass, std::uint32_t a_root)
		{
			auto& readback = a_pass.readback;
			auto& decode = a_pass.decode;
			SizeRoots(decode, std::size_t(a_root) + 1);
			const auto& rootList = a_pass.rootList;
			const void* node = a_root < a_pass.roots ? rootList.nodes[a_root] : nullptr;
			if (!node || a_root >= rootList.rows.size()) {
				// So the slot writes again if it returns.
				node = nullptr;
				if (a_root < readback.rootWritten.size())
					readback.rootWritten[a_root] = Readback::kWrittenNone;
			} else {
				const auto& row = rootList.rows[a_root];
				bool visible = a_pass.cutPending;
				const bool listed = a_root < readback.roots.size() && readback.roots[a_root].generation == row.generation && readback.roots[a_root].known;
				if (!visible)
					visible = !listed || readback.roots[a_root].visible || readback.roots[a_root].outFrame > a_pass.window;
				const std::uint8_t wanted = visible ? Readback::kWrittenSet : Readback::kWrittenClear;
				if (a_pass.full || readback.rootWritten[a_root] != wanted || readback.rootWrittenGeneration[a_root] != row.generation) {
					readback.rootWritten[a_root] = wanted;
					readback.rootWrittenGeneration[a_root] = row.generation;
					a_pass.list.writes.push_back({ const_cast<void*>(node), node, visible });
				}
			}
			if (node == decode.rootNode[a_root])
				return;
			// Its geometry writes through it, and listing a node as a fade root ends the verdict of the entry with that root.
			for (const std::uint32_t object : decode.rootMembers[a_root])
				decode.objects.Add(object);
			VisitEntry(decode, decode.rootNode[a_root]);
			VisitEntry(decode, node);
			decode.rootNode[a_root] = node;
		}

		inline void ListUnderRoot(VisibilityDecode& a_decode, std::uint32_t a_object, std::uint32_t a_root)
		{
			auto& current = a_decode.objectRoot[a_object];
			if (a_root == current)
				return;
			if (current != kUnlisted)
				Unlist(a_decode.rootMembers[current], a_decode.objectRootAt, a_object);
			if (a_root != kUnlisted) {
				SizeRoots(a_decode, std::size_t(a_root) + 1);
				List(a_decode.rootMembers[a_root], a_decode.objectRootAt, a_object);
			}
			current = a_root;
		}

		/** @brief A move takes its share out first. An entry whose members change is written again. */
		inline void ListUnderEntry(VisibilityDecode& a_decode, std::uint32_t a_object, const void* a_root)
		{
			auto& current = a_decode.objectEntry[a_object];
			if (a_root == current)
				return;
			Share(a_decode, a_object, 0);
			const auto moved = [&](auto& a_entry, const void* a_key) {
				a_entry.written = Readback::kWrittenNone;
				a_decode.Mark(a_key, a_entry);
			};
			if (current) {
				auto& entry = a_decode.entries.find(current)->second;
				Unlist(entry.members, a_decode.objectEntryAt, a_object);
				moved(entry, current);
			}
			if (a_root) {
				auto& entry = a_decode.entries[a_root];
				List(entry.members, a_decode.objectEntryAt, a_object);
				moved(entry, a_root);
			}
			current = a_root;
		}

		void JudgeObject(Pass& a_pass, std::uint32_t a_object)
		{
			auto& readback = a_pass.readback;
			auto& decode = a_pass.decode;
			const auto& tables = a_pass.tables;
			SizeObjects(decode, std::size_t(a_object) + 1);
			const bool held = a_object < a_pass.objects;
			auto* geometry = held ? tables.objectGeometry[a_object] : nullptr;
			const bool drawn = geometry && !tables.IsLayer(a_object);
			const std::uint32_t root = drawn ? a_pass.rootList.RootOf(a_object) : kNoFadeRoot;
			ListUnderRoot(decode, a_object, root != kNoFadeRoot ? root : kUnlisted);
			ListUnderEntry(decode, a_object, drawn && root == kNoFadeRoot ? tables.listedRoot[a_object] : nullptr);
			const void* const entry = decode.objectEntry[a_object];
			const bool judgedEntry = entry && a_pass.entryRoots && a_pass.entryRoots->Contains(entry) && !a_pass.rootList.Contains(entry);
			// The root it writes through.
			const void* rootNode = root != kNoFadeRoot ? decode.rootNode[root] : judgedEntry ? entry :
			                                                                                   nullptr;
			// Without a fade root a geometry DCLF does not draw in the main view (such as a shadow-only one) keeps its bit.
			std::uint8_t share = 0;
			if (judgedEntry && a_object < tables.objects.size() &&
				(!(tables.objects[a_object].flags & kObjectMember) || (tables.objects[a_object].flags & (kObjectNoBindings | kObjectShadowOnly | kObjectFree)))) {
				share = kShareResidue;
				rootNode = nullptr;
			}
			if (!rootNode) {
				Share(decode, a_object, share);
				if (a_object < readback.objectWrittenGeometry.size())
					readback.objectWrittenGeometry[a_object] = nullptr;
				return;
			}
			bool visible = a_pass.cutPending;
			if (!visible && a_object < readback.objects.size())
				visible = readback.objects[a_object].visible || readback.objects[a_object].outFrame > a_pass.window;
			if (judgedEntry)
				share = visible ? kShareListed | kShareVisible : kShareListed;
			Share(decode, a_object, share);
			const std::uint8_t wanted = visible ? Readback::kWrittenSet : Readback::kWrittenClear;
			if (!a_pass.full && readback.objectWritten[a_object] == wanted && readback.objectWrittenGeometry[a_object] == geometry)
				return;
			readback.objectWritten[a_object] = wanted;
			readback.objectWrittenGeometry[a_object] = geometry;
			a_pass.list.writes.push_back({ geometry, rootNode, visible, true });
		}

		/** @brief An entry's root is visible when any counted geometry is, and unwritten while one is engine residue. */
		void JudgeEntry(Pass& a_pass, const void* a_root)
		{
			const auto it = a_pass.decode.entries.find(a_root);
			auto& entry = it->second;
			entry.marked = false;
			if (entry.members.empty()) {
				a_pass.decode.entries.erase(it);
				return;
			}
			if (!entry.listed || entry.residue) {
				entry.written = Readback::kWrittenNone;
				return;
			}
			const bool visible = a_pass.cutPending || entry.visible;
			const std::uint8_t wanted = visible ? Readback::kWrittenSet : Readback::kWrittenClear;
			if (!a_pass.full && entry.written == wanted)
				return;
			entry.written = wanted;
			a_pass.list.writes.push_back({ const_cast<void*>(a_root), a_root, visible });
		}

		/** @brief True when the pass must visit everything. */
		bool VisitChangedObjects(VisibilityDecode& a_decode, const SceneTables& a_tables, bool a_full, std::uint32_t a_cut, bool a_cutPending)
		{
			bool everything = a_full;
			// Clearing the slots invalidates the log, so the cursor can follow it alone.
			if (!a_decode.changes.Continues(a_tables.changeLog, 0u)) {
				everything = true;
				a_decode.changes.Restart(0u);
			} else {
				for (const auto& change : a_decode.changes.Unread(a_tables.changeLog))
					a_decode.objects.Add(change.slot);
			}
			a_decode.changes.Advance(a_tables.changeLog);
			if (a_cutPending && a_decode.cutVisited != a_cut) {
				a_decode.cutVisited = a_cut;
				everything = true;
			}
			return everything;
		}

		/** @brief The objects under the entries that got a verdict or lost it. */
		void VisitMovedEntries(VisibilityDecode& a_decode, const Readback::Batch& a_newest, bool a_everything)
		{
			if (a_newest.entryRoots == a_decode.entryRoots)
				return;
			const auto visitGone = [&](const EntryRoots* a_from, const EntryRoots* a_to) {
				if (a_from)
					for (const void* root : a_from->roots)
						if (!a_to || !a_to->Contains(root))
							VisitEntry(a_decode, root);
			};
			if (!a_everything) {
				visitGone(a_decode.entryRoots.get(), a_newest.entryRoots.get());
				visitGone(a_newest.entryRoots.get(), a_decode.entryRoots.get());
			}
			a_decode.entryRoots = a_newest.entryRoots;
		}

		/** @brief The rows the journal marked since the roots were judged. */
		void VisitMarkedRoots(VisibilityDecode& a_decode, const SceneTables& a_tables, const Api::RootListView& a_rootList, std::size_t a_roots, bool& a_everything)
		{
			if (a_everything || !a_decode.rootsHeld) {
				a_everything = true;
			} else if (const auto* family = RootFamilyOf(a_tables)) {
				family->Journal().Take().ForEachRun(a_decode.rootEpoch, a_roots, [&](std::uint64_t a_first, std::uint64_t a_count) {
					for (std::uint64_t r = a_first; r < a_first + a_count; ++r)
						a_decode.roots.Add(static_cast<std::uint32_t>(r));
				});
			}
			a_decode.rootEpoch = a_rootList.contentEpoch;
			a_decode.rootsHeld = true;
		}

		void VisitExpired(VisibilityDecode& a_decode, std::uint32_t a_window)
		{
			while (!a_decode.expiries.empty() && a_decode.expiries.front().frame <= a_window) {
				std::pop_heap(a_decode.expiries.begin(), a_decode.expiries.end(), std::greater<>{});
				const auto expiry = a_decode.expiries.back();
				a_decode.expiries.pop_back();
				(expiry.root ? a_decode.roots : a_decode.objects).Add(expiry.slot);
			}
		}

		/** @brief Includes slots only the decoder still has state for. */
		void VisitEverything(VisibilityDecode& a_decode, std::size_t a_roots, std::size_t a_objects)
		{
			for (std::size_t r = 0, end = std::max(a_roots, a_decode.rootNode.size()); r < end; ++r)
				a_decode.roots.Add(static_cast<std::uint32_t>(r));
			for (std::size_t o = 0, end = std::max(a_objects, a_decode.objectRoot.size()); o < end; ++o)
				a_decode.objects.Add(static_cast<std::uint32_t>(o));
			for (auto& [root, entry] : a_decode.entries)
				a_decode.Mark(root, entry);
		}

		/**
		 * @brief The kAccumulated writes that differ from the last ask, or all on a full write. Null for none. A slot is visible if in view in
		 * either of the last two decoded frames or during an unanswered camera cut. A root without a verdict is visible, an object is not.
		 */
		Readback::Writes* PrepareWrites(Readback& a_readback, VisibilityDecode& a_decode, const Readback::Batch& a_newest, bool a_reset)
		{
			DCLF_ZONE("CS.DCLF.VisibilityPrepare");
			const auto& tables = *a_newest.tables;
			const std::uint32_t cut = a_readback.cutFrame.load(std::memory_order_acquire);
			const bool cutPending = cut && a_readback.decodedFrame < cut;
			// The main thread set every root at the cut and held back older clears, so the first batch after it rewrites everything.
			const bool cutAnswered = cut && !cutPending && a_readback.cutAnswered != cut;
			const bool full = a_reset || cutAnswered || a_readback.refreshWanted.exchange(false, std::memory_order_acq_rel);
			if (cutAnswered)
				a_readback.cutAnswered = cut;
			const auto rootList = Extensions::RootListOf(tables);
			const std::size_t roots = rootList.nodes.size(), objects = tables.objectGeometry.size();
			if (a_readback.rootWritten.size() < roots) {
				a_readback.rootWritten.resize(roots, Readback::kWrittenNone);
				a_readback.rootWrittenGeneration.resize(roots, 0u);
			}
			if (a_readback.objectWritten.size() < objects) {
				a_readback.objectWritten.resize(objects, Readback::kWrittenNone);
				a_readback.objectWrittenGeometry.resize(objects, nullptr);
			}
			bool everything = VisitChangedObjects(a_decode, tables, full, cut, cutPending);
			VisitMovedEntries(a_decode, a_newest, everything);
			VisitMarkedRoots(a_decode, tables, rootList, roots, everything);
			const std::uint32_t window = a_readback.previousDecodedFrame;
			VisitExpired(a_decode, window);
			if (everything)
				VisitEverything(a_decode, roots, objects);
			auto* list = new Readback::Writes();
			list->frame = a_newest.frame;
			Pass pass{ a_readback, a_decode, tables, rootList, a_newest.entryRoots.get(), roots, objects, window, cutPending, full, *list };
			// In this order, since objects take their root's node and entries count their objects' shares.
			for (const std::uint32_t r : a_decode.roots.list)
				JudgeRoot(pass, r);
			for (std::size_t k = 0; k < a_decode.objects.list.size(); ++k)
				JudgeObject(pass, a_decode.objects.list[k]);
			for (const void* entry : std::exchange(a_decode.entriesMarked, {}))
				JudgeEntry(pass, entry);
			a_decode.roots.Clear();
			a_decode.objects.Clear();
			if (list->writes.empty()) {
				delete list;
				return nullptr;
			}
			list->tables = a_newest.tables;
			list->retirement = a_newest.retirement;
			return list;
		}

		using Engine::FlagsOf;
		using Engine::kFlagAccumulated;
		using Engine::kFlagHidden;
		using Engine::kObjectFlags;

		/** @brief Main thread. Atomic, and no write when the bit is already right. */
		void Store(void* a_node, bool a_set)
		{
			std::atomic_ref<std::uint32_t> flags(*reinterpret_cast<std::uint32_t*>(static_cast<std::byte*>(a_node) + kObjectFlags));
			if (((flags.load(std::memory_order_relaxed) & kFlagAccumulated) != 0) == a_set)
				return;
			if (a_set)
				flags.fetch_or(kFlagAccumulated, std::memory_order_relaxed);
			else
				flags.fetch_and(~kFlagAccumulated, std::memory_order_relaxed);
		}

		/**
		 * @brief Main thread. Sets kAccumulated from a visible geometry up to its root, since receivers test every level. Never clears, as a stale
		 * bit above an out-of-view geometry is harmless. Writes only if the chain reaches the root.
		 */
		void SetChain(Readback& a_readback, RE::NiAVObject* a_geometry, const void* a_root)
		{
			auto& chain = a_readback.chain;
			chain.clear();
			RE::NiAVObject* node = a_geometry->parent;
			for (; node && node != a_root; node = node->parent)
				chain.push_back(node);
			if (!node)
				return;
			for (auto* between : chain) {
				std::atomic_ref<std::uint32_t> flags(*reinterpret_cast<std::uint32_t*>(reinterpret_cast<std::byte*>(between) + kObjectFlags));
				if (!(flags.load(std::memory_order_relaxed) & kFlagAccumulated))
					flags.fetch_or(kFlagAccumulated, std::memory_order_relaxed);
			}
		}

		/** @brief Main thread, each frame, as DrawWorld_BuildSceneLists does (AE 36643). */
		void CellRoots()
		{
			const auto* shaderState = CS_ENGINE_READ(ShaderManagerState, globals::game::smState);
			const auto* sceneNode = shaderState ? shaderState->shadowSceneNode[0] : nullptr;
			if (!sceneNode)
				return;
			auto* root = Engine::ObjectRoot(*sceneNode);
			auto* objectRoot = root ? root->AsNode() : nullptr;
			if (!objectRoot || Engine::IsHidden(objectRoot))
				return;
			// Every child of the object root that is not hidden.
			for (const auto& child : Engine::Children(*objectRoot)) {
				auto* node = child ? child->AsNode() : nullptr;
				if (!node || node->GetFlags().any(RE::NiAVObject::Flag::kHidden))
					continue;
				std::atomic_ref<std::uint32_t> flags(*reinterpret_cast<std::uint32_t*>(reinterpret_cast<std::byte*>(node) + kObjectFlags));
				if (!(flags.load(std::memory_order_relaxed) & kFlagAccumulated))
					flags.fetch_or(kFlagAccumulated, std::memory_order_relaxed);
			}
		}

		/** @brief Render thread, once a region's run is done and before the next one is submitted. */
		void Harvest(std::vector<Readback::Batch*>& a_harvested, Readback::Armed&& a_armed, const org::RunReadback::ListRead& a_read)
		{
			// Events past the list's end come again next frame, and the list grows.
			if (a_read.words) {
				auto* batch = new Readback::Batch();
				batch->frame = a_armed.frame;
				batch->resetEpoch = a_armed.resetEpoch;
				batch->tables = std::move(a_armed.tables);
				batch->retirement = std::move(a_armed.retirement);
				batch->entryRoots = std::move(a_armed.entryRoots);
				const auto* list = reinterpret_cast<const VisibilityEvent*>(a_read.words + kVisibilityEventHeaderWords);
				batch->events.assign(list, list + std::min(a_read.count, a_read.capacity));
				a_harvested.push_back(batch);
			}
			// Without words the GPU reports the frame's changes next frame.
		}

		/** @brief Render thread. So no region keeps its scene until its run commits again. */
		void HarvestCompleted(Readback& a_readback)
		{
			a_readback.armed.Submitted([] { return ::RenderGraph::Frame::Retirement::SubmittedPoint(); });
			std::vector<Readback::Batch*> harvested;
			a_readback.armed.TakeCompleted(::RenderGraph::Frame::Retirement::Clock()->Completed(), [&](std::uint32_t a_region, Readback::Armed&& a_armed) {
				a_readback.list->ReadList(a_region, [&](const org::RunReadback::ListRead& a_read) { Harvest(harvested, std::move(a_armed), a_read); });
			});
			PostVisibility(a_readback, harvested);
		}
	}

	namespace
	{
		/** @brief The decode lane's pass. */
		void DecodePending()
		{
			const auto held = CurrentReadback();
			if (!held)
				return;
			auto& readback = *held;
			std::vector<std::unique_ptr<Readback::Batch>> batches;
			readback.inbox.Drain([&](Readback::Batch* a_batch) { batches.emplace_back(a_batch); });
			const std::uint32_t ended = readback.endedFrame.load(std::memory_order_acquire);
			std::erase_if(batches, [&](const auto& a_batch) { return a_batch->frame <= ended; });
			if (batches.empty())
				return;
			DCLF_ZONE("CS.DCLF.VisibilityDecode");
			std::ranges::stable_sort(batches, {}, [](const auto& a_batch) { return a_batch->frame; });
			auto& state = DecodeOf(readback);
			for (const auto& batch : batches) {
				// A GPU frame's batch can arrive after the CPU batch that began the verdicts again.
				if (batch->frame >= state.startedFrame)
					state.restarted = Apply(readback, state, *batch) || state.restarted;
			}
			// Never back to older tables: the next newer pass judges what a late batch marked.
			if (batches.back()->frame >= state.passedFrame) {
				state.passedFrame = batches.back()->frame;
				if (auto* writes = PrepareWrites(readback, state, *batches.back(), std::exchange(state.restarted, false))) {
					const std::uint32_t frame = writes->frame;
					readback.writes.Push(writes);
					// The world may have ended since the check above. Then either this or LeaveWorldVisibility sees the other's part, and no list
					// holds the old world's tables through a load.
					std::atomic_thread_fence(std::memory_order_seq_cst);
					if (frame <= readback.endedFrame.load(std::memory_order_relaxed))
						DropWrites(readback);
				}
			}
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
		// Reads the region if its last run was not harvested yet. The lease retired, so that run is done.
		std::vector<Readback::Batch*> harvested;
		const auto commit = readback.list->CommitList(org::host::CurrentRun(*host), [&](const org::RunReadback::ListRead& a_read) {
			if (auto last = readback.armed.Take(a_read.region))
				Harvest(harvested, std::move(*last), a_read);
		});
		PostVisibility(readback, harvested);
		const std::uint32_t frameSlot = commit.region;
		if (frameSlot >= readback.armed.Size())
			return;
		// A version the decoder has not followed is zero-filled from growth. Both start again, even if only one is new.
		auto& followed = a_scene.visibilityReportedFollowed;
		const auto &roots = Adopted().Of(a_scene.visibilityRootReported), &objects = Adopted().Of(a_scene.visibilityObjectReported);
		if (!followed[0].Holds(roots) || !followed[1].Holds(objects)) {
			followed[0].Filled(roots);
			followed[1].Filled(objects);
			++readback.resetEpoch;
		}
		// After CPU frames the reported words are the last GPU frame's.
		if (readback.cpuReported.exchange(false, std::memory_order_acq_rel))
			++readback.resetEpoch;
		// A zero count, the run's stamp, which the read matches, and the reset epoch for the pass.
		const std::uint32_t header[kVisibilityEventHeaderWords]{ 0u, commit.stamp, readback.resetEpoch, 0u };
		a_uploads(a_scene.visibilityEvents, header, sizeof(header), 0);
		VisibilityReadback::Armed armed;
		armed.frame = Scene::FrameView::Get().SceneStep();
		armed.resetEpoch = readback.resetEpoch;
		armed.tables = Scene::FrameView::Get().AcceptedTables();
		armed.retirement = Scene::FrameView::Get().InstalledRetirement();
		armed.entryRoots = Scene::FrameView::Get().GetEntryRoots();
		readback.armed.Arm(frameSlot, std::move(armed));
	}

	void Draws::PostCpuVisibility(VisibilityReadback::Batch* a_batch)
	{
		// Without a readback nobody reads the verdicts.
		const auto readback = CurrentReadback();
		if (!readback) {
			delete a_batch;
			return;
		}
		readback->cpuReported.store(true, std::memory_order_release);
		PostVisibility(*readback, { &a_batch, 1 });
	}

	void Draws::AdoptVisibilityReadback(const std::shared_ptr<VisibilityReadback>& a_readback)
	{
		currentReadback.Publish(std::make_shared<const std::weak_ptr<Readback>>(a_readback));
	}

	void IndirectDraws::KickVisibilityReadback()
	{
		if (impl->scene && impl->scene->visibilityReadback)
			HarvestCompleted(*impl->scene->visibilityReadback);
	}

	void IndirectDraws::LeaveWorldVisibility()
	{
		if (!impl->scene || !impl->scene->visibilityReadback)
			return;
		auto& r = *impl->scene->visibilityReadback;
		// The next world gives the slots to other objects.
		++r.resetEpoch;
		Direct::RestartCpuVisibility();
		r.armed.Clear();
		// Before the drain, so a batch that a late cull posts after it is dropped by the lane.
		r.endedFrame.store(Scene::FrameView::Get().SceneStep(), std::memory_order_release);
		std::atomic_thread_fence(std::memory_order_seq_cst);
		r.inbox.Drain([](Readback::Batch* a_batch) { delete a_batch; });
		// The lane may have decoded the last frame after LeaveWorldWrites. The next world's first list is a full one.
		DropWrites(r);
	}

	void IndirectDraws::LeaveWorldWrites()
	{
		if (!impl->scene || !impl->scene->visibilityReadback)
			return;
		auto& r = *impl->scene->visibilityReadback;
		DropWrites(r);
		r.writtenTables.reset();
		r.writtenRoots = {};
		r.writtenEntryRoots.reset();
		r.refreshWanted.store(true, std::memory_order_release);
	}

	void IndirectDraws::NoteCameraCut(std::uint32_t a_frame)
	{
		if (!impl->scene || !impl->scene->visibilityReadback)
			return;
		// Both halves note cuts, and the render half may be an update behind.
		Util::AtomicMax(impl->scene->visibilityReadback->cutFrame, a_frame);
	}

	void IndirectDraws::WriteAccumulated()
	{
		if (!impl->scene || !impl->scene->visibilityReadback)
			return;
		auto& r = *impl->scene->visibilityReadback;
		// In frame order.
		Readback::Writes* ordered = r.writes.TakeInOrder();
		const std::uint32_t cut = r.cutFrame.load(std::memory_order_acquire);
		const bool wrote = ordered != nullptr;
		// Replaced every call, so nothing older is kept past a frame.
		r.writtenTables = Scene::FrameView::Get().AcceptedTables();
		r.writtenRoots = r.writtenTables ? Extensions::RootListOf(*r.writtenTables) : Api::RootListView{};
		r.writtenEntryRoots = Scene::FrameView::Get().GetEntryRoots();
		// Everything listed is visible at a new camera cut. Before the lists, since one may already hold the verdicts of the cut's frame, which
		// the decoder writes once.
		if (cut && r.cutWritten != cut && r.writtenTables) {
			r.cutWritten = cut;
			const auto& tables = *r.writtenTables;
			const auto& rootList = r.writtenRoots;
			std::vector<std::uint8_t> written(rootList.nodes.size(), 0u);
			for (std::size_t root = 0; root < rootList.nodes.size(); ++root) {
				const void* node = rootList.nodes[root];
				if (!node || root >= rootList.rows.size())
					continue;
				written[root] = 1;
				Store(const_cast<void*>(node), true);
				r.rootVerdicts.insert_or_assign(node, true);
			}
			for (std::size_t o = 0; o < tables.objectGeometry.size(); ++o) {
				auto* geometry = tables.objectGeometry[o];
				if (!geometry || tables.IsLayer(static_cast<std::uint32_t>(o)))
					continue;
				const std::uint32_t root = rootList.RootOf(static_cast<std::uint32_t>(o));
				if (root < written.size() && written[root]) {
					Store(geometry, true);
					SetChain(r, geometry, rootList.nodes[root]);
					continue;
				}
				const RE::NiAVObject* entryNode = tables.listedRoot[o];
				if (root != kNoFadeRoot || !entryNode || !r.writtenEntryRoots || !r.writtenEntryRoots->Contains(entryNode) || rootList.Contains(entryNode))
					continue;
				r.rootVerdicts.insert_or_assign(entryNode, true);
				Store(const_cast<RE::NiAVObject*>(entryNode), true);
				Store(geometry, true);
				SetChain(r, geometry, entryNode);
			}
		}
		for (auto* list = ordered; list;) {
			// Sets only. The full write after the cut restores the clears.
			const bool beforeCut = cut && list->frame < cut;
			// Its nodes live while it holds its publication's retirement node.
			for (const auto& write : list->writes) {
				if (beforeCut && !write.set)
					continue;
				Store(write.node, write.set);
				if (!write.geometry)
					r.rootVerdicts.insert_or_assign(write.node, write.set);
				else if (write.set)
					SetChain(r, static_cast<RE::NiAVObject*>(write.node), write.root);
			}
			auto* following = list->next;
			delete list;
			list = following;
		}
		// Forget verdicts of roots no longer listed.
		if (wrote && ++r.verdictPrunes >= 60) {
			r.verdictPrunes = 0;
			for (auto it = r.rootVerdicts.begin(); it != r.rootVerdicts.end();)
				it = (r.writtenTables && r.writtenRoots.Contains(it->first)) ||
				             (r.writtenEntryRoots && r.writtenEntryRoots->Contains(it->first)) ?
				         std::next(it) :
				         r.rootVerdicts.erase(it);
		}
		CellRoots();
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
		// Still listed, so a kept verdict for a freed node cannot answer for another at its address.
		if (!(r.writtenTables && r.writtenRoots.Contains(a_root)) &&
			!(r.writtenEntryRoots && r.writtenEntryRoots->Contains(a_root)))
			return false;
		a_visible = it->second;
		return true;
	}

}
