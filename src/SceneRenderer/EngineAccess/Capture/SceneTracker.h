#pragma once

#include "SceneRenderer/EngineAccess/Capture/ChangeOrder.h"
#include "SceneRenderer/EngineAccess/Capture/LoadedCapture.h"
#include "SceneRenderer/EngineAccess/Capture/PushStack.h"
#include "SceneRenderer/EngineAccess/Capture/SceneCapture.h"

#include <ORGModuleServices/Async/PinnedVersions.h>

#include <atomic>
#include <memory>
#include <span>
#include <vector>

namespace SceneRenderer
{
	/** @brief An immutable sorted set of keys that the game thread replaces and the hooks read lock-free on any thread. */
	class PublishedSet
	{
	public:
		/** @brief Game thread. */
		void Publish(std::vector<const void*> a_keys);
		/** @brief Any thread. Whether either key is in the set, which never holds null. */
		bool Has(const void* a_key, const void* a_other = nullptr) const;

	private:
		std::atomic<const std::vector<const void*>*> shown{ nullptr };
		std::unique_ptr<const std::vector<const void*>> current;  // game thread
	};

	/**
	 * @brief The scene's event stack: attaches, detaches, hook value updates and channel events, from any thread. One lock-free stack, so they
	 * apply in push order, a plain detach after its wait (PushHeldDetaches). A detach names only its root, and the scene pass finds what was
	 * under it in the mirror. References are released with their batch on the main thread.
	 */
	class SceneTracker
	{
	public:
		enum class EventType : std::uint8_t
		{
			Attached,
			Detached,
			Updated,  // in the same order as the attaches and detaches
			Stacked,  // after what its thread pushed before it
		};

		struct Event
		{
			Event* next = nullptr;
			EventType type = EventType::Attached;
			RE::NiPointer<RE::NiAVObject> node;
			std::shared_ptr<SceneCapture::Records> captured;  // its nodes are also the scene tree's (ScenePublish::TreeLane)
			// Identity only. The scene pass lists what it takes with it from the mirror (SceneMirror::Below).
			const void* detachedRoot = nullptr;
			// A detach's (SceneCapture::NextSequence at its hook). The mirror keeps the records a capture took after it.
			std::uint64_t sequence = 0;
			// At the hook, identities only.
			std::vector<const void*> ancestors;
			// An Updated event's values, or an attach's write of its parent (SceneCapture::CaptureChildEdit), applied after its capture.
			SceneCapture::Update update;
			// Released with the batch on the main thread. Not the update's, because the mirror keeps copies of updates, whose last release would
			// land on the scene work.
			std::vector<RE::NiPointer<RE::NiRefObject>> pins;
			// The game half's own captures, ordered with the hooks' events so a capture never overwrites a newer write.
			bool mirrorOnly = false;
			// An unheld root leaving its owner's array. The category capture follows it with a diff, so it forces no full capture.
			bool unheldExit = false;
			// Push time (steady clock, ns) and frame, for latency reports.
			std::int64_t stampNs = 0;
			// A Stacked event's. The pinned roots are held in `pins`, the named roots are keys the pusher holds.
			std::uint32_t stackedChannel = ~0u;
			std::uint64_t stackedToken = 0;
			std::vector<const void*> stackedPinned, stackedNamed;
		};

		static SceneTracker& Get();

		void Install();

		/** @brief Oldest first. The caller owns the list. */
		Event* Drain();
		static void FreeEvents(Event* a_head);

		/** @brief After the engine's. a_parent's array took the child: another node than its parent for the particle manager's master systems. */
		void PushAttached(RE::NiAVObject* a_child, const RE::NiAVObject* a_parent = nullptr);
		static void CollectAncestors(const RE::NiAVObject* a_node, std::vector<const void*>& a_out);
		/** @brief Before the engine's, while the child is still in its array. */
		void PushDetached(RE::NiAVObject* a_child, const RE::NiAVObject* a_parent = nullptr);
		/** @brief Main thread, at the game update's capture. Pushes detaches held back for an attach of the same child. */
		void PushHeldDetaches();
		static std::uint64_t HeldDetachRounds();
		/** @brief Any thread, after a hook's write to a_key: a_read makes the update from the live object. */
		template <class Read>
		void PushWritten(const void* a_key, Read&& a_read)
		{
			ChangeOrder::PushWrite<SceneCapture::SequenceHold>([&] { LoadedCapture::NoteWrite(a_key); }, &SceneCapture::NextSequence, std::forward<Read>(a_read), [&](SceneCapture::Update&& a_update, std::uint64_t a_number) {
					a_update.sequence = a_number;
					PushUpdate(std::move(a_update)); }, [] { SceneCapture::NoteAbandoned("a value's capture", nullptr); });
		}
		/**
		 * @brief The caller marked the write (LoadedCapture::NoteWrite), then numbered it, and its SequenceHold is open. On the one stack, so a
		 * reused address never gets an earlier object's values.
		 */
		void PushUpdate(SceneCapture::Update&& a_update, std::vector<RE::NiPointer<RE::NiRefObject>>&& a_pins = {});
		/**
		 * @brief Game thread, in the game half. Pushes its own capture, marked mirror-only, and takes a_event. The held detach of a_root, an
		 * Attached capture's root, goes just before it.
		 */
		void PushCaptured(Event* a_event, const RE::NiAVObject* a_root = nullptr);
		/** @brief Applied after the attaches the thread pushed before. */
		void PushStacked(std::uint32_t a_channel, std::uint64_t a_token, std::span<RE::NiAVObject* const> a_pinned, std::span<RE::NiAVObject* const> a_named);

		/** @brief A hidden store, a detach or an attach under the watched subtree. The node is an identity, never dereferenced. */
		struct SubtreeEvent
		{
			enum class Kind : std::uint8_t
			{
				Hidden,
				Shown,
				Removed,
				Attached,
			};
			const RE::NiAVObject* node = nullptr;
			Kind kind = Kind::Hidden;
		};
		/** @brief Game thread, in the game half. Edits under the root, but not its own stores, go onto SubtreeEvents from now on. */
		static void WatchSubtree(const RE::NiAVObject* a_root);
		/** @brief Game thread, in the game half. Keys the hidden hook looks up, since a stored object under construction has no parents to walk. */
		static void WatchSubtreeMembers(std::vector<const void*> a_members);
		/**
		 * @brief For their one consumer on the game thread. A stack, because the consumer takes every edit finished before its drain as applied:
		 * it reads live bits beside them, and starts a new root by dropping what was pushed before.
		 */
		static PushStack<SubtreeEvent>& SubtreeEvents();

		/** @brief Game thread, in the game half. The nodes the category capture finds category nodes through. Their edits count CategoryEdits. */
		static void WatchCategoryNodes(std::vector<const void*> a_nodes);
		/** @brief Any thread. Since the start. */
		static std::uint64_t CategoryEdits();
		/** @brief Game thread, in the game half, once a frame. Frees replaced sets no reader holds. */
		static void RetireCategoryNodes();

		/** @brief Game thread, in the game half. The unheld roots' owner, whose child edits count UnheldEdits instead of CategoryEdits. */
		static void WatchUnheldOwner(const RE::NiAVObject* a_owner);
		/** @brief Any thread. A parentless root came or went apart from the owner's child edits (GeometryRoots). After its event's push. */
		static void CountUnheldEdit();
		/** @brief Any thread. Since the start, with those CountUnheldEdit counted. */
		static std::uint64_t UnheldEdits();

	private:
		void Push(Event* a_event);
		/** @brief a_unpushed names the event from its making until the queue has it. */
		void PushAttachedHeld(RE::NiAVObject* a_child, const RE::NiAVObject* a_parent, Event*& a_unpushed);
		void PushDetachedInHook(RE::NiAVObject* a_child, const RE::NiAVObject* a_parent);
		/** @brief An exception ended a hook of a_child. Its move open on this thread ends, and the scene pass gets what it held. */
		void AbandonMove(const RE::NiAVObject* a_child);
		/** @brief The first attach in the world pushes the world root's capture before its own, under its SequenceHold. */
		void PushWorldRoot();
		void CaptureWorldRoot(RE::NiAVObject& a_root);
		/** @brief Links the chain at once, then wakes the pump. */
		void PushChain(Event* a_oldest, Event* a_newest, std::uint32_t a_wakes);
		/**
		 * @brief a_attached: after an attach, else before a detach. Returns whether a_parent is the unheld roots' owner. With a_categoryEdit, a
		 * category edit is reported there for the caller to count after its push.
		 */
		static bool NoteEdit(const RE::NiAVObject* a_child, const RE::NiAVObject* a_parent, bool a_inWorld, bool a_attached, std::uint64_t a_ticket,
			const std::shared_ptr<SceneCapture::Records>& a_captured = nullptr, std::uint32_t a_slot = 0, bool* a_categoryEdit = nullptr);
		static void CountCategoryEdit();

		// The events hold engine references, so what is left at process end stays.
		org::runtime::IntrusiveStack<Event, &Event::next, org::runtime::QueueTeardown::Leak> head;
		bool installed = false;
	};
}
