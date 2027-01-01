#pragma once

// What a component's hooks receive: the live tables, their own state and a few coordinator services, never the coordinator itself.

#include "SceneRenderer/Api/CoordinatorComponents.h"
#include "SceneRenderer/Api/MainRanges.h"

#include <ankerl/unordered_dense.h>

#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace SceneRenderer
{
	struct LiveTables;
	struct FadeSeedItem;
	class SceneMirror;
	namespace Scene
	{
		class Coordinator;
	}
}

namespace SceneRenderer::Api
{
	// Scene lane only.
	class CoordinatorComponentContext
	{
	public:
		CoordinatorComponentContext(LiveTables& a_tables, const std::shared_ptr<void>& a_state, Scene::Coordinator& a_coordinator, std::uint32_t a_component) :
			tables(a_tables), state(a_state), coordinator(a_coordinator), component(a_component) {}

		LiveTables& tables;
		const std::shared_ptr<void>& state;

		template <class T>
		T& State() const
		{
			return *static_cast<T*>(state.get());
		}
		// Another component's state.
		const std::shared_ptr<void>& StateOf(CoordinatorComponentId a_component) const;

		// The fade node of a_slot's property as the mirror holds it, and its capture kind. Reads no engine memory.
		const void* MirroredFadeNode(std::uint32_t a_slot, std::uint32_t& a_kind) const;
		// A reference to a_node held by a_slot's entry, for a newly listed owner. Null when the entry holds a different node: the render
		// thread is then asked, and the component is called again as resident.
		RE::NiPointer<RE::NiAVObject> HoldFadeNode(std::uint32_t a_slot, const void* a_node) const;
		// Releases an engine reference through the retirement chain and the retire queue, on the main thread.
		void HandBack(RE::NiPointer<RE::NiAVObject>&& a_reference) const;
		void HandBack(std::vector<RE::NiPointer<RE::NiAVObject>>& a_references) const;
		void HandBack(RE::NiPointer<RE::NiRefObject>&& a_reference) const;
		struct TrackedWrite
		{
			bool tracked = false;
			std::uint32_t slot = ~0u;
			bool streamWaiting = false;  // its last record write waited for its second vertex stream
		};
		TrackedWrite TrackedWriteOf(const RE::BSGeometry* a_geometry) const;
		// Writes a_geometry's tracked entry in full this walk. Returns false if it is not tracked.
		bool ScheduleWrite(RE::BSGeometry* a_geometry) const;
		// The tracked entry's own reference, or null when not tracked.
		RE::BSGeometry* TrackedGeometry(const void* a_key) const;
		// The range retires until no publication names it, then comes back through Retirement::recycled.
		void RetireRange(std::uint32_t a_first, std::uint32_t a_count) const;
		// For the next frame's start to hand to this component.
		void RequestSeed(FadeSeedItem&& a_seed) const;
		// As this pass's events left it. No engine memory.
		const SceneMirror& Mirror() const;
		MirroredNode MirroredNodeOf(const void* a_key) const;

		// The object slot columns a component reads, and the fixed main range ordinals it writes. Per event, never per object per frame.
		std::uint32_t ObjectSlots() const;
		const RE::BSGeometry* ObjectGeometry(std::uint32_t a_slot) const;
		// The slots a_slot takes in its fixed range, one per range it draws.
		std::uint32_t RangeSpan(std::uint32_t a_slot) const;
		// The same for a member with drawn ranges a_ranges (Records.h's kRange bits).
		static std::uint32_t RangeSpanOf(std::uint32_t a_ranges);
		// Each object slot's ordinal in its fixed range, or ~0u. Resized to the object slots first.
		std::span<std::uint32_t> SizedRangeOrdinals() const;
		std::span<std::uint32_t, kFixedMainRanges> RangeCounts() const;
		// a_slot's ordinal moved or it left its range, so its draw's inputs changed.
		void NoteRangeOrdinalChanged(std::uint32_t a_slot) const;
		// Never 0, for a check run once per pass.
		std::uint32_t PassStamp() const;

		// Marks on scene roots, written only while the mirror's events are applied, before the adds.
		// a_ownHide makes the mirror count the subtree's hide as the component's. Returns the mark it displaced.
		Mark MarkRoot(const void* a_key, std::uint64_t a_token, std::uint8_t a_side, bool a_ownHide) const;
		// Erases a_key's mark if it is this component's with a_token. Returns whether it did.
		bool UnmarkRoot(const void* a_key, std::uint64_t a_token) const;
		Mark MarkOf(const void* a_key) const;

		// The commit's vetoes, one byte per entry.
		// Observe resets the entry's observed slots. A veto set during settle applies in the same commit.
		void SetEntryVeto(const void* a_entry, std::uint8_t a_veto) const;
		// What the commit recorded of a_slot while Observe kept it out of the set.
		ObservedState ObservedSlot(std::uint32_t a_slot) const;
		// Whether a_slot is a layer's. A publication claims a layer with its base geometry.
		bool LayerSlot(std::uint32_t a_slot) const;
		// Asks for the commit to run live, so settle is called, whatever the vetoes.
		void SetCommitLive(bool a_live) const;
		// Does nothing when a_entry is not tracked.
		void Requeue(const void* a_entry, std::uint8_t a_flags) const;
		TrackedState TrackedStateOf(const void* a_entry) const;
		// Forces the next publication, which carries the delta to the component's adoption.
		void PublishDelta(std::shared_ptr<const void> a_delta) const;
		// What the scene lane knows of a root's subtree. It is empty only with nothing lacking, a place and nothing untracked: otherwise an
		// object may still be on its way.
		struct SubtreeState
		{
			bool recorded = false;        // the mirror has a record of the root
			bool lacking = false;         // it lacks the root's or one below it, which is on its way
			bool placed = false;          // the root is under a node the scene draws from
			bool left = false;            // no record, and its detach is why
			std::uint32_t untracked = 0;  // geometries with a record and no entry. While a batch's events are applied, its attaches have none yet.
		};
		// Appends the tracked entries under a_root as the mirror holds the subtree.
		[[nodiscard]] SubtreeState SubtreeEntries(const void* a_root, std::vector<const void*>& a_out) const;

	private:
		Scene::Coordinator& coordinator;
		std::uint32_t component;
	};

	class AccumulatedPatch
	{
	public:
		std::uint64_t chain;  // the decal draw chain key for an object drawn in a kept order
	};

	class SlotRewrite
	{
	public:
		bool written;  // the slot's scene half was rewritten
	};

	class WalkScheduling
	{
	public:
		bool full;
	};

	// A walk's write of an entry of the followed class, and the second vertex stream resolve gives it. Lives on the merge's stack.
	class EntryWrite
	{
	public:
		RE::BSGeometry& geometry;
		// The entry's held source node, such as a dynamic shape's parent, or null.
		RE::NiNode* source = nullptr;
		// The stream's float4 positions, leased by owner, and their region of the scene's positions buffer.
		const float* positions = nullptr;
		std::uint32_t vertexCount = 0;
		std::uint64_t generation = 0;
		std::shared_ptr<const std::vector<float>> owner;
		std::uint32_t region = ~0u;  // kNoFirst means none
	};
}

namespace SceneRenderer::Extensions
{
	// Game thread, in the game half, in registration order.
	void ComponentsAdopt(std::span<const std::vector<std::shared_ptr<const void>>> a_deltas);
}
