#include "SceneRenderer/EngineAccess/Capture/SceneTracker.h"
#include "SceneRenderer/EngineAccess/Capture/AlwaysRender.h"
#include "SceneRenderer/EngineAccess/Capture/GeometryRoots.h"
#include "SceneRenderer/EngineAccess/Capture/LoadedCapture.h"
#include "SceneRenderer/EngineAccess/Capture/SceneWriter.h"
#include "SceneRenderer/EngineAccess/Capture/SkinPartitionWatch.h"
#include "SceneRenderer/EngineAccess/SceneClock.h"
#include "SceneRenderer/EngineAccess/Walkers.h"
#include "Snapshot/EngineReads.h"
#include "Snapshot/Holders.h"
#include "Snapshot/Retire.h"
#include "Utils/Clocks.h"

#include "RenderGraph/Fatal.h"
#include "SceneRenderer/Gpu/ScenePublish.h"
#include "SceneRenderer/Gpu/SceneTreeLane.h"
#include "SceneRenderer/Gpu/SceneValueLane.h"
#include "SceneRenderer/Scene/FrameView/FrameView.h"
#include "SceneRenderer/Scene/SceneWake.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <vector>

namespace SceneRenderer
{
	namespace
	{
		constexpr std::uint32_t WakeBit(SceneWake a_wake) { return 1u << static_cast<std::uint32_t>(a_wake); }

		/** @brief Events of one child, linked as the stack links them: the newest first. */
		struct ChildEvents
		{
			const RE::NiAVObject* child = nullptr;
			SceneTracker::Event* oldest = nullptr;
			SceneTracker::Event* newest = nullptr;

			void Add(SceneTracker::Event* a_event)
			{
				a_event->next = newest;
				newest = a_event;
				if (!oldest)
					oldest = a_event;
			}
		};

		// SWF reports every child edit, including subclass overrides and the remove-all (AE 70295). A move is pushed whole at its attach, so no
		// scene pass takes its detach alone and erases what the attach keeps.
		struct MoveGroup : ChildEvents
		{
			std::uint32_t wakes = 0;
		};
		thread_local MoveGroup t_move;

		/** @brief A capture taken for something else than the mirror ends none. */
		void EndPartitionWatches(const SceneCapture::GeometryRecord& a_geometry)
		{
			// A skinned decal's record has none to give (SceneCapture::CaptureGeometry).
			if (a_geometry.skinPartition && !a_geometry.ownBuffers)
				SkinPartitionWatch::Captured(a_geometry.skinPartition);
		}
		void EndPartitionWatches(const SceneCapture::Records& a_records)
		{
			if (SkinPartitionWatch::Any())
				for (const auto& geometry : a_records.geometries)
					EndPartitionWatches(geometry);
		}

		// The one lock in the tracker, since an attach must take its held detach back, which a push-only stack can't do. It covers one search of a
		// single game update's detaches. The render thread never takes it.
		std::mutex heldDetachLock;
		std::vector<ChildEvents> heldDetaches;  // each waits for an attach of the same child or the game update's capture
		std::atomic<std::uint32_t> heldDetachCount{ 0 };
		std::atomic<std::uint64_t> heldDetachRounds{ 0 };

		ChildEvents TakeHeldDetach(const RE::NiAVObject* a_child)
		{
			ChildEvents detach;
			if (!heldDetachCount.load(std::memory_order_acquire))
				return detach;
			std::scoped_lock lock(heldDetachLock);
			if (const auto held = std::ranges::find(heldDetaches, a_child, &ChildEvents::child); held != heldDetaches.end()) {
				detach = *held;
				heldDetaches.erase(held);
				heldDetachCount.fetch_sub(1, std::memory_order_release);
			}
			return detach;
		}

		void StampWoken(SceneTracker::Event* a_event)
		{
			a_event->stampNs = Util::ClockNs();
		}

		void OnChildAttached(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			const auto& event = *reinterpret_cast<const SWF_ChildEvent*>(a_event);
			auto* child = static_cast<RE::NiAVObject*>(event.child);
			SceneTracker::Get().PushAttached(child, static_cast<const RE::NiAVObject*>(event.parent));
		}

		void OnChildDetaching(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			const auto& event = *reinterpret_cast<const SWF_ChildEvent*>(a_event);
			auto* child = static_cast<RE::NiAVObject*>(event.child);
			if (event.flags & SWF_CHILD_REPARENT) {
				// The engine's attach of this child is in progress on this thread, so no other move can be.
				if (t_move.child && t_move.child != child)
					::RenderGraph::Fatal("Drawcall Limit Fix", fmt::format("a move of {} began on thread {} while the move of {} was open", static_cast<const void*>(child),
																   ::GetCurrentThreadId(), static_cast<const void*>(t_move.child)));
				t_move.child = child;
			}
			SceneTracker::Get().PushDetached(child, static_cast<const RE::NiAVObject*>(event.parent));
		}

		void OnChildDetached(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			const auto& event = *reinterpret_cast<const SWF_ChildEvent*>(a_event);
			const auto& child = *static_cast<const RE::NiAVObject*>(event.child);  // lifetime-ok: in its hook
			ScenePublish::NoteDetached(child, *static_cast<const RE::NiAVObject*>(event.parent));
			// A child in a portal graph's always-render list stays in the world without its parent.
			if (!child.parent && AlwaysRender::Listed(&child))
				GeometryRoots::JoinedUnder(child);
		}

		void OnChildrenCompacted(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			const auto* node = static_cast<const RE::NiNode*>(reinterpret_cast<const SWF_NodeEvent*>(a_event)->node);
			LoadedCapture::NoteWrite(node);
			ScenePublish::NoteSlots(*node);
		}

		void OnMultiBoundMoved(const SWF_EventHeader* a_event, std::uintptr_t*, void*)
		{
			ScenePublish::ValueLane::PublishNode(*static_cast<const RE::NiAVObject*>(reinterpret_cast<const SWF_NodeEvent*>(a_event)->node));
		}

		// Compared by the hooks, never dereferenced except for descendants' parent chains.
		std::atomic<const RE::NiAVObject*> watchedRoot{ nullptr };

		/** @brief a_root itself counts. Call on the hook's thread, where the chain is alive. */
		bool Under(const RE::NiAVObject* a_object, const RE::NiAVObject* a_root)
		{
			for (std::uint32_t depth = 0; a_object && depth <= Engine::kMaxParentDepth; ++depth, a_object = a_object->parent)
				if (a_object == a_root)
					return true;
			return false;
		}

		PublishedSet categoryNodes;
		PublishedSet subtreeMembers;
		org::async::Retired<std::unique_ptr<const std::vector<const void*>>> retiredSets;  // game thread: replaced, maybe still read
		std::atomic<std::uint64_t> categoryEdits{ 0 };
		// Compared by the hooks, never dereferenced.
		std::atomic<const RE::NiAVObject*> unheldOwner{ nullptr };
		std::atomic<std::uint64_t> unheldEdits{ 0 };
	}

	void PublishedSet::Publish(std::vector<const void*> a_keys)
	{
		std::erase(a_keys, nullptr);
		std::ranges::sort(a_keys);
		a_keys.erase(std::unique(a_keys.begin(), a_keys.end()), a_keys.end());
		if (current ? *current == a_keys : a_keys.empty())
			return;
		auto set = std::make_unique<const std::vector<const void*>>(std::move(a_keys));
		shown.store(set.get(), std::memory_order_seq_cst);
		// The seq_cst store comes before this epoch, so a reader pinned at it or later loads the replacement.
		if (current)
			retiredSets.Add(org::async::ReaderEpochs::Advance(), std::move(current));
		current = std::move(set);
	}

	bool PublishedSet::Has(const void* a_key, const void* a_other) const
	{
		// From before the load to after the last use, so a replaced set outlives its readers.
		const org::async::ReaderEpochs::Pin pin;
		const auto* set = shown.load(std::memory_order_seq_cst);
		return set && (std::ranges::binary_search(*set, a_key) || (a_other && std::ranges::binary_search(*set, a_other)));
	}

	SceneTracker& SceneTracker::Get()
	{
		static SceneTracker tracker;
		return tracker;
	}

	void SceneTracker::Install()
	{
		SceneWriter::Follow(SWF_EVENT_CHILD_ATTACHED, &OnChildAttached);
		SceneWriter::Follow(SWF_EVENT_CHILD_DETACHING, &OnChildDetaching);
		SceneWriter::Follow(SWF_EVENT_CHILD_DETACHED, &OnChildDetached);
		SceneWriter::Follow(SWF_EVENT_CHILDREN_COMPACTED, &OnChildrenCompacted);
		SceneWriter::Follow(SWF_EVENT_MULTIBOUND_MOVED, &OnMultiBoundMoved);
		installed = true;
		logger::info("[DCLF] Scene tracking subscribed to SceneWriterFramework's child edits");
		// The parentless roots the portal graphs draw join and leave the world through their list, not a child edit.
		AlwaysRender::Install();
		LoadedCapture::Install();
	}

	void SceneTracker::Push(Event* a_event)
	{
		// Only edits that should reach the frame at once wake the pump and are stamped for latency. Per-frame node and geometry values wake
		// nothing.
		SceneWake source = SceneWake::Count;
		switch (a_event->type) {
		case EventType::Attached:
			// A loader's subtree attached outside the world wakes nothing. Its world attach does.
			if (a_event->captured)
				source = SceneWake::Attach;
			break;
		case EventType::Detached:
			source = SceneWake::Detach;
			break;
		case EventType::Updated:
			if (a_event->update.hiddenEvent)
				source = SceneWake::Hidden;
			else if (a_event->update.leaf)
				source = SceneWake::Leaf;
			else if (std::holds_alternative<SceneCapture::PropertyRecord>(a_event->update.record))
				source = SceneWake::PropertyUpdate;
			else if (std::holds_alternative<SceneCapture::AlphaRecord>(a_event->update.record))
				source = SceneWake::AlphaUpdate;
			else if (a_event->update.fields & SceneCapture::NodeRecord::kSwitch)
				source = SceneWake::SwitchEvent;
			break;
		case EventType::Stacked:
			source = SceneWake::Channel;
			break;
		}
		if (source != SceneWake::Count)
			StampWoken(a_event);
		if (!t_move.child) {
			PushChain(a_event, a_event, source != SceneWake::Count ? WakeBit(source) : 0u);
			return;
		}
		// A move open on this thread holds its events until its attach pushes them all.
		t_move.Add(a_event);
		if (source != SceneWake::Count)
			t_move.wakes |= WakeBit(source);
		if (a_event->type != EventType::Attached || a_event->node.get() != t_move.child)
			return;
		const MoveGroup move = std::exchange(t_move, {});
		PushChain(move.oldest, move.newest, move.wakes);
	}

	void SceneTracker::PushChain(Event* a_oldest, Event* a_newest, std::uint32_t a_wakes)
	{
		head.PushChain(a_newest, a_oldest);
		for (std::uint32_t wake = 0; wake < static_cast<std::uint32_t>(SceneWake::Count); ++wake)
			if (a_wakes & (1u << wake))
				WakeScenePass(static_cast<SceneWake>(wake));
	}

	void SceneTracker::PushHeldDetaches()
	{
		if (heldDetachCount.load(std::memory_order_acquire)) {
			std::vector<ChildEvents> taken;
			{
				std::scoped_lock lock(heldDetachLock);
				taken.swap(heldDetaches);
				heldDetachCount.store(0, std::memory_order_release);
			}
			for (const auto& held : taken)
				PushChain(held.oldest, held.newest, WakeBit(SceneWake::Detach));
		}
		heldDetachRounds.fetch_add(1, std::memory_order_release);
	}

	std::uint64_t SceneTracker::HeldDetachRounds()
	{
		return heldDetachRounds.load(std::memory_order_acquire);
	}

	void SceneTracker::PushCaptured(Event* a_event, const RE::NiAVObject* a_root)
	{
		if (!a_event)
			return;
		a_event->mirrorOnly = true;
		if (a_event->captured)
			EndPartitionWatches(*a_event->captured);
		// A held detach of the root goes first, so the scene pass applies it before the capture, never after.
		if (a_root && a_event->type == EventType::Attached)
			if (const ChildEvents detach = TakeHeldDetach(a_root); detach.oldest)
				PushChain(detach.oldest, detach.newest, WakeBit(SceneWake::Detach));
		Push(a_event);
	}

	// The nearest ones. What is above only matters for noticing that it left the world.
	static constexpr std::size_t kMaxAncestors = 32;

	void SceneTracker::CollectAncestors(const RE::NiAVObject* a_node, std::vector<const void*>& a_out)
	{
		// On the hook's thread, while the engine holds the chain.
		for (const RE::NiAVObject* parent = a_node ? a_node->parent : nullptr; parent && a_out.size() < kMaxAncestors; parent = parent->parent)
			a_out.push_back(parent);
	}

	void SceneTracker::PushWorldRoot()
	{
		// Every other node in the world came by an attach, which captured it.
		static std::atomic<const RE::NiAVObject*> pushed{ nullptr };
		auto* root = const_cast<RE::NiAVObject*>(SceneCapture::WorldRoot());
		// Relaxed: the numbers order this capture among the others, so a second thread need not wait for it.
		if (!root || pushed.load(std::memory_order_relaxed) == root || pushed.exchange(root, std::memory_order_relaxed) == root)
			return;
		Util::RunToEnd([&] { CaptureWorldRoot(*root); },
			[&](bool a_abnormal) {
				// The next attach takes it.
				if (a_abnormal)
					pushed.store(nullptr, std::memory_order_relaxed);
			});
	}

	void SceneTracker::CaptureWorldRoot(RE::NiAVObject& a_root)
	{
		auto* const root = &a_root;
		auto records = SceneCapture::CaptureAttached(*root);
		if (!records)
			return;
		logger::info("[DCLF] scene tracker: the world root '{}' captured with {} nodes and {} geometries under it", root->name.c_str(), records->nodes.size(),
			records->geometries.size());
		auto* event = new Event{};
		event->type = EventType::Attached;
		event->node.reset(root);
		event->captured = ScenePublish::TreeLane::Share(std::move(records));
		ScenePublish::NoteWorldRoot(*root, event->captured);
		PushCaptured(event, root);
	}

	void SceneTracker::PushAttached(RE::NiAVObject* a_child, const RE::NiAVObject* a_parent)
	{
		if (!a_child)
			return;
		Event* unpushed = nullptr;
		// Until the push: the capture names materials whose captures it pushes on their own queue.
		Util::WhileHeld([] { return SceneCapture::SequenceHold(); }, [&](const SceneCapture::SequenceHold&) { PushAttachedHeld(a_child, a_parent, unpushed); },
			[&] {
				// Its references may be the last by then, and this can be any thread.
				if (unpushed)
					Snapshot::Retire::PushOwner(std::shared_ptr<Event>(unpushed));
				// The attach's reads come before its message to the tree and its event, so a fault in them leaves neither. The mirror goes without the
				// subtree, and a detach that waited for this attach takes out what it had of it.
				AbandonMove(a_child);
				SceneCapture::NoteAbandoned("an attach's capture", a_child);
			});
	}

	void SceneTracker::AbandonMove(const RE::NiAVObject* a_child)
	{
		if (t_move.child != a_child)
			return;
		const MoveGroup move = std::exchange(t_move, {});
		if (move.oldest)
			PushChain(move.oldest, move.newest, move.wakes);
	}

	void SceneTracker::PushAttachedHeld(RE::NiAVObject* a_child, const RE::NiAVObject* a_parent, Event*& a_unpushed)
	{
		// The parent's list alone: its child is either below the same waiting root or that root, which an attach reads again.
		LoadedCapture::NoteWrite(a_parent ? a_parent : a_child->parent);  // lifetime-ok: in its hook
		auto* event = a_unpushed = new Event{};
		event->type = EventType::Attached;
		event->node.reset(a_child);
		CollectAncestors(a_child, event->ancestors);
		// Before the capture looks whether the child is in the world: a detach above it on another thread then has the later number.
		const std::uint64_t ticket = SceneCapture::NextSequence();
		event->captured = ScenePublish::TreeLane::Share(SceneCapture::CaptureAttached(*a_child, true));
		if (event->captured) {
			EndPartitionWatches(*event->captured);
			PushWorldRoot();
			if (const auto* parent = a_child->parent)  // lifetime-ok: in the attach's hook
				event->update = SceneCapture::CaptureChildEdit(*parent, *a_child, event->captured->sequence);
		}
		// The nodes the captured geometries draw join after this event: the geometries are in the world then.
		const auto rootOwners = event->captured ? GeometryRoots::OwnersIn(*event->captured) : std::vector<const RE::BSGeometry*>{};
		// For a parentless root the node whose array took it. A category edit is counted after the push, so the pass that applies a category
		// capture that saw it has the event too.
		bool categoryEdit = false;
		NoteEdit(a_child, a_parent ? a_parent : a_child->parent, event->captured != nullptr, true, ticket, event->captured, event->update.childSlot, &categoryEdit);
		if (const auto* root = watchedRoot.load(std::memory_order_acquire); root && a_child != root && Under(a_child, root))
			SubtreeEvents().Push(SubtreeEvent{ a_child, SubtreeEvent::Kind::Attached });
		// The held detach of this child goes with its attach, so the scene pass applies them together as a move.
		const ChildEvents detach = TakeHeldDetach(a_child);
		a_unpushed = nullptr;
		if (detach.oldest && !t_move.child) {
			std::uint32_t wakes = WakeBit(SceneWake::Detach);
			if (event->captured) {
				StampWoken(event);
				wakes |= WakeBit(SceneWake::Attach);
			}
			event->next = detach.newest;
			PushChain(detach.oldest, event, wakes);
		} else {
			if (detach.oldest)
				PushChain(detach.oldest, detach.newest, WakeBit(SceneWake::Detach));
			Push(event);
		}
		if (categoryEdit)
			CountCategoryEdit();
		GeometryRoots::Joined(rootOwners);
	}

	void SceneTracker::PushDetached(RE::NiAVObject* a_child, const RE::NiAVObject* a_parent)
	{
		if (!a_child)
			return;
		Util::RunToEnd([&] { PushDetachedInHook(a_child, a_parent); },
			[&](bool a_abnormal) {
				// The engine's part of the move doesn't run either.
				if (a_abnormal)
					AbandonMove(a_child);
			});
	}

	void SceneTracker::PushDetachedInHook(RE::NiAVObject* a_child, const RE::NiAVObject* a_parent)
	{
		// Before the engine's store, unlike every other write. Only a capture being taken now could miss it, and no other thread reaches a
		// subtree that is still on its loader's.
		LoadedCapture::NoteWrite(a_parent ? a_parent : a_child->parent);  // lifetime-ok: in its hook
		// The child's parent is still the node it leaves.
		const bool inWorld = SceneCapture::InWorld(a_child);
		if (inWorld)
			GeometryRoots::Leaving(*a_child);
		const bool unheldExit = NoteEdit(a_child, a_parent ? a_parent : a_child->parent, inWorld, false, 0);
		// Before the engine can free any of them.
		if (const auto* root = watchedRoot.load(std::memory_order_acquire); root && a_child != root && Under(a_child, root))
			Engine::ForEachLive(a_child, [](RE::NiAVObject& a_object, std::uint32_t) { SubtreeEvents().Push(SubtreeEvent{ &a_object, SubtreeEvent::Kind::Removed }); });
		// A subtree outside the world left it with a node above, whose detach takes it out of the mirror too.
		if (!inWorld)
			return;
		auto* event = new Event{};
		event->type = EventType::Detached;
		event->unheldExit = unheldExit;
		event->detachedRoot = a_child;
		CollectAncestors(a_child, event->ancestors);
		// A local will do: from here on only the scene's own memory is written, and the child's count, which the hook's caller keeps alive.
		const SceneCapture::SequenceHold hold;
		// Numbered at the hook, so a capture of the subtree back in the world outranks it however late a held detach is pushed. Numbered last, since
		// another thread's capture still finds the subtree in place until the hook returns, and one numbered later than this would keep it.
		event->sequence = SceneCapture::NextSequence();
		// The engine re-equips with a detach and attach of the same child, which no scene pass may split. So a plain detach waits for that attach
		// or the game update's capture, pinned so no new object takes its address. No capture runs until a load ends, so its detaches don't wait.
		if (!t_move.child && !Scene::FrameView::LoadingMenuOpen()) {
			event->pins.emplace_back(a_child);
			StampWoken(event);
			std::scoped_lock lock(heldDetachLock);
			auto held = std::ranges::find(heldDetaches, static_cast<const RE::NiAVObject*>(a_child), &ChildEvents::child);
			if (held == heldDetaches.end()) {
				held = heldDetaches.insert(held, ChildEvents{ a_child });
				heldDetachCount.fetch_add(1, std::memory_order_release);
			}
			held->Add(event);
			return;
		}
		Push(event);
	}

	void SceneTracker::PushStacked(std::uint32_t a_channel, std::uint64_t a_token, std::span<RE::NiAVObject* const> a_pinned, std::span<RE::NiAVObject* const> a_named)
	{
		if (!a_token)
			return;
		auto* event = new Event{};
		event->type = EventType::Stacked;
		event->stackedChannel = a_channel;
		event->stackedToken = a_token;
		// Pinned while the pusher holds them, and released through the retire queue on the main thread. Named roots are keys only.
		event->stackedPinned.reserve(a_pinned.size());
		event->pins.reserve(a_pinned.size());
		for (auto* root : a_pinned)
			if (root) {
				event->stackedPinned.push_back(root);
				event->pins.emplace_back(root);
			}
		event->stackedNamed.reserve(a_named.size());
		for (auto* root : a_named)
			if (root)
				event->stackedNamed.push_back(root);
		Push(event);
	}

	void SceneTracker::PushUpdate(SceneCapture::Update&& a_update, std::vector<RE::NiPointer<RE::NiRefObject>>&& a_pins)
	{
		if (!installed)
			return;
		if (const auto* geometry = std::get_if<SceneCapture::GeometryRecord>(&a_update.record); geometry && (a_update.fields & SceneCapture::GeometryRecord::kSkin))
			EndPartitionWatches(*geometry);
		if (a_update.leaf)
			EndPartitionWatches(*a_update.leaf);
		if (a_update.hiddenEvent && watchedRoot.load(std::memory_order_acquire))
			// The stored object may be under construction with no parent yet.
			if (const auto* record = std::get_if<SceneCapture::NodeRecord>(&a_update.record); record && subtreeMembers.Has(record->key))
				SubtreeEvents().Push(SubtreeEvent{ static_cast<const RE::NiAVObject*>(record->key), (record->flags & 1u) ? SubtreeEvent::Kind::Hidden : SubtreeEvent::Kind::Shown });
		ScenePublish::NoteUpdate(a_update);
		auto* event = new Event{};
		event->type = EventType::Updated;
		event->update = std::move(a_update);
		event->pins = std::move(a_pins);
		Push(event);
	}

	SceneTracker::Event* SceneTracker::Drain()
	{
		return head.TakeInOrder();
	}

	void SceneTracker::FreeEvents(Event* a_head)
	{
		while (a_head) {
			Event* next = a_head->next;
			delete a_head;
			a_head = next;
		}
	}

	void SceneTracker::CountCategoryEdit()
	{
		categoryEdits.fetch_add(1, std::memory_order_release);
	}

	bool SceneTracker::NoteEdit(const RE::NiAVObject* a_child, const RE::NiAVObject* a_parent, bool a_inWorld, bool a_attached, std::uint64_t a_ticket,
		const std::shared_ptr<SceneCapture::Records>& a_captured, std::uint32_t a_slot, bool* a_categoryEdit)
	{
		if (a_attached)
			ScenePublish::NoteAttached(a_child, a_parent, a_inWorld, a_ticket, a_captured, a_slot);
		else
			ScenePublish::NoteDetaching(a_child, a_parent, a_inWorld);
		// The particle manager holds its masters without being their parent, so its edits are counted apart.
		const auto* owner = unheldOwner.load(std::memory_order_acquire);
		const bool unheld = owner && a_parent == owner;
		if (unheld)
			unheldEdits.fetch_add(1, std::memory_order_release);
		if (categoryNodes.Has(a_child, unheld ? nullptr : a_parent)) {
			if (a_categoryEdit)
				*a_categoryEdit = true;
			else
				CountCategoryEdit();
		}
		return unheld;
	}

	void SceneTracker::WatchSubtree(const RE::NiAVObject* a_root)
	{
		watchedRoot.store(a_root, std::memory_order_release);
	}

	void SceneTracker::WatchSubtreeMembers(std::vector<const void*> a_members)
	{
		subtreeMembers.Publish(std::move(a_members));
	}

	PushStack<SceneTracker::SubtreeEvent>& SceneTracker::SubtreeEvents()
	{
		static PushStack<SubtreeEvent> edits;
		return edits;
	}

	void SceneTracker::WatchCategoryNodes(std::vector<const void*> a_nodes)
	{
		categoryNodes.Publish(std::move(a_nodes));
	}

	std::uint64_t SceneTracker::CategoryEdits()
	{
		return categoryEdits.load(std::memory_order_acquire);
	}

	void SceneTracker::RetireCategoryNodes()
	{
		retiredSets.Collect([](std::unique_ptr<const std::vector<const void*>>&&) {});
	}

	void SceneTracker::WatchUnheldOwner(const RE::NiAVObject* a_owner)
	{
		unheldOwner.store(a_owner, std::memory_order_release);
	}

	void SceneTracker::CountUnheldEdit()
	{
		unheldEdits.fetch_add(1, std::memory_order_release);
	}

	std::uint64_t SceneTracker::UnheldEdits()
	{
		return unheldEdits.load(std::memory_order_acquire);
	}

	namespace
	{
		[[maybe_unused]] const bool g_heldDetachHolders = ::Snapshot::Holders::Register({ .name = "DCLF.SceneTracker.HeldDetaches", .bound = ::Snapshot::Holders::Bound::Frame, .side = ::Snapshot::Holders::Side::Any, .count = [] { return ::Snapshot::Holders::Count{ .items = heldDetachCount.load(std::memory_order_relaxed) }; }, .holds = "a detach event held until its root's next attach or capture" });
	}
}
