#pragma once

// Coordinator components: feature state the scene coordinator keeps beside its residents, such as table rows or owned engine nodes, and
// the hooks that keep it in step with them.

#include "SceneRenderer/Api/EngineEvents.h"
#include "SceneRenderer/Api/ObjectContributors.h"

#include <cstdint>
#include <memory>
#include <span>
#include <string_view>

namespace SceneRenderer
{
	enum class WaitReason : std::uint8_t;  // Scene/Model/Publication.h
}

namespace SceneRenderer::Api
{
	class CoordinatorComponentContext;
	class AccumulatedPatch;
	class SlotRewrite;
	class WalkScheduling;
	class EntryWrite;

	using CoordinatorComponentId = RegistrationId<struct CoordinatorComponentTag>;

	/** @brief A component's mark on a scene root, for the entries under it. Erased when the root detaches. */
	struct Mark
	{
		CoordinatorComponentId component;
		std::uint64_t token = 0;
		std::uint8_t side = 0;
		explicit operator bool() const { return static_cast<bool>(component); }
	};

	/** @brief Entry vetoes keep the entry's slots out of the set. Observe also records what the commit would have applied. */
	inline constexpr std::uint8_t kVetoHold = 1, kVetoObserve = 2;

	/** @brief Slots recommits the entry's slots. Reevaluate retakes its verdict if it was classified, ReevaluateAlways regardless. */
	inline constexpr std::uint8_t kRequeueSlots = 1, kRequeueReevaluate = 2, kRequeueReevaluateAlways = 4;

	/** @brief A node as the mirror holds it. Valid only until the hook returns. Never dereference the keys. */
	struct MirroredNode
	{
		bool known = false;
		const void* parent = nullptr;  // null for a root
		const void* rtti = nullptr;
		std::uint32_t kind = 0;                 // kMirroredKind* bits
		std::span<const void* const> children;  // by engine slot, null slots kept, in OnVisible order
		std::span<const void* const> captured;  // the node capture contribution's list, only for kMirroredKindCaptured
	};

	struct TrackedState
	{
		bool tracked = false;
		bool classified = false;   // a pass took its verdict and nothing has asked again
		bool leafWaiting = false;  // written while the mirror had no record of it
		std::uint32_t slot = ~0u, layerSlot = ~0u;
		std::uint8_t reason = 0;  // candidate verdict (Ineligible)
		std::uint8_t veto = 0;    // kVetoHold, kVetoObserve or 0
		bool waiting = false;     // its slot waits to join the set
		WaitReason waitWhy{};     // the first reason of its last wait
		bool resident = false;
	};

	/** @brief What the commit recorded for an observed slot. */
	struct ObservedState
	{
		const void* geometry = nullptr;  // null if not evaluated since the Observe veto
		std::uint8_t phases = 0;
		bool ready = false;  // all phases present and not waiting
	};

	/** @brief deltas are this component's, oldest first. */
	struct AdoptionContext
	{
		std::span<const std::shared_ptr<const void>> deltas;
	};

	/**
	 * @brief A coordinator component. Hooks are optional and run on the scene lane in registration order, once per event.
	 * make creates the state before the first hook.
	 */
	struct CoordinatorComponent
	{
		/** @brief Follows a slot's record. written may repeat. released comes after Residency::left, before the slot's object is reset. */
		struct Slots
		{
			void (*written)(const CoordinatorComponentContext& a_context, std::uint32_t a_slot) = nullptr;
			void (*released)(const CoordinatorComponentContext& a_context, std::uint32_t a_slot) = nullptr;
		};

		/** @brief Follows a slot's residency. resident may repeat. */
		struct Residency
		{
			void (*resident)(const CoordinatorComponentContext& a_context, std::uint32_t a_slot) = nullptr;
			void (*left)(const CoordinatorComponentContext& a_context, std::uint32_t a_slot) = nullptr;
		};

		/** @brief patched runs after a slot's accumulated half is written. joinsDone brings derived state up to date and writes the live tables. */
		struct Accumulate
		{
			void (*patched)(const CoordinatorComponentContext& a_context, std::uint32_t a_slot, const AccumulatedPatch& a_patch) = nullptr;
			void (*joinsDone)(const CoordinatorComponentContext& a_context) = nullptr;
		};

		struct Walk
		{
			void (*begun)(const CoordinatorComponentContext& a_context) = nullptr;
			void (*scheduling)(const CoordinatorComponentContext& a_context, WalkScheduling& a_scheduling) = nullptr;
			void (*rewritten)(const CoordinatorComponentContext& a_context, std::uint32_t a_slot, const SlotRewrite& a_rewrite) = nullptr;
			void (*ended)(const CoordinatorComponentContext& a_context) = nullptr;
		};

		/**
		 * @brief Core lets go of what the component holds.
		 *
		 * - reset: the slot tables are about to be cleared. Hand references back through the retirement chain.
		 * - recycled: no publication names this range, which the component retired, any more.
		 */
		struct Retirement
		{
			void (*reset)(const CoordinatorComponentContext& a_context) = nullptr;
			void (*forgot)(const CoordinatorComponentContext& a_context, const void* a_entry) = nullptr;
			void (*recycled)(const CoordinatorComponentContext& a_context, std::uint32_t a_first, std::uint32_t a_count) = nullptr;
		};

		enum class Resolution : std::uint8_t
		{
			Ready,    // the record is written
			Waiting,  // a later event of the component will rewrite it: claimed, not drawn until then
			Refused,  // no source or no room: not drawn. The component's events still retry it.
		};

		/**
		 * @brief Writes of the entry class this component follows.
		 *
		 * - resolve: fills the entry's second vertex stream. Return Waiting only when a later event is certain, or the entry waits for good.
		 * - streamed: points the slot at that stream.
		 */
		struct EntryClassHooks
		{
			EntryClass follows = EntryClass::None;
			void (*listed)(const CoordinatorComponentContext& a_context, const EntryWrite& a_write) = nullptr;
			Resolution (*resolve)(const CoordinatorComponentContext& a_context, EntryWrite& a_write) = nullptr;
			void (*streamed)(const CoordinatorComponentContext& a_context, std::uint32_t a_slot, EntryWrite& a_write) = nullptr;
		};

		/**
		 * @brief Engine channel events.
		 *
		 * - keys: a channel with a drain, every pass, possibly with none. Never dereference a key unless the coordinator tracks it.
		 * - stacked: an event of a channel without a drain, in its place among the attaches and detaches.
		 * - applied: every pass, after its whole batch.
		 * - detached, underMark: only for the component that made the mark, which is already erased when detached runs.
		 */
		struct Events
		{
			void (*keys)(const CoordinatorComponentContext& a_context, EngineChannelId a_channel, std::span<const void* const> a_keys) = nullptr;
			void (*stacked)(const CoordinatorComponentContext& a_context, EngineChannelId a_channel, const Stacked& a_event) = nullptr;
			void (*applied)(const CoordinatorComponentContext& a_context) = nullptr;
			void (*detached)(const CoordinatorComponentContext& a_context, const void* a_key, const Mark& a_mark) = nullptr;
			void (*underMark)(const CoordinatorComponentContext& a_context, const void* a_geometry, const Mark& a_mark) = nullptr;
			void (*switched)(const CoordinatorComponentContext& a_context, const void* a_switch) = nullptr;
		};

		/**
		 * @brief The commit and the publication.
		 *
		 * - settle: veto changes made here apply in the same commit. a_live is false on a load screen, where members are not decided.
		 * - take: takes the component's own queues before the pass collects events.
		 */
		struct Commit
		{
			void (*settle)(const CoordinatorComponentContext& a_context, bool a_live) = nullptr;
			void (*take)(const CoordinatorComponentContext& a_context) = nullptr;
			void (*published)(const CoordinatorComponentContext& a_context) = nullptr;
		};

		/** @brief Runs every game half on the game thread. Keep only game-half state here. */
		struct Adoption
		{
			void (*adopt)(const AdoptionContext& a_context) = nullptr;
		};

		std::string_view name;
		std::shared_ptr<void> (*make)() = nullptr;
		Slots slots;
		Residency residency;
		Accumulate accumulate;
		Walk walk;
		Retirement retirement;
		EntryClassHooks entryClass;
		Events events;
		Commit commit;
		Adoption adoption;
	};
}
