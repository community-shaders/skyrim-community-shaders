#pragma once

#include "SceneRenderer/EngineAccess/Walkers.h"
#include "SceneRenderer/EngineAccess/Capture/SceneCapture.h"

#include <ankerl/unordered_dense.h>

#include <array>
#include <deque>
#include <span>
#include <string>
#include <utility>

namespace DCLF
{
	namespace Diagnostics
	{
		struct SceneView;
	}
}

namespace SceneRenderer
{
	/**
	 * @brief The coordinator's copy of the engine's scene, built from the records the hooks captured and applied in event order.
	 * Only ApplyEvents writes it. Pool evaluations read it while it is unchanged. CS_DCLF_PARITY checks it against live captures.
	 */
	class SceneMirror
	{
		friend struct DCLF::Diagnostics::SceneView;

	public:
		using KeySet = ankerl::unordered_dense::set<const void*>;
		using FieldMap = ankerl::unordered_dense::map<std::uintptr_t, std::uint32_t>;
		static std::uintptr_t Key(const void* a_object, std::uint8_t a_type) { return reinterpret_cast<std::uintptr_t>(a_object) | a_type; }
		static std::pair<std::uint8_t, const void*> TypeOfKey(std::uintptr_t a_key) { return { static_cast<std::uint8_t>(a_key & 3u), reinterpret_cast<const void*>(a_key & ~std::uintptr_t{ 3 }) }; }
		/** @brief The record type (node 0, geometry 1, property 2, alpha 3) and key of an update. */
		static std::pair<std::uint8_t, const void*> TypeOf(const SceneCapture::Update& a_update);

		/** @brief A capture's records copied off the lane, so Apply can move them in instead of copying. */
		struct Prepared
		{
			std::vector<SceneCapture::NodeRecord> nodes;
			std::vector<SceneCapture::GeometryRecord> geometries;
			std::vector<SceneCapture::PropertyRecord> properties;
			std::vector<SceneCapture::AlphaRecord> alphas;
		};
		/** @brief Pure. Reads the capture alone, so it runs on any thread in any order. a_kind is node 0, geometry 1, property 2, alpha 3. */
		static void Prepare(const SceneCapture::Records& a_records, std::uint32_t a_kind, std::uint32_t a_frame, Prepared& a_out);
		/** @brief Newest wins. With a_prepared the records are moved in. */
		void Apply(const SceneCapture::Records& a_records, Prepared* a_prepared = nullptr);
		/** @brief Parity only. None should be kept. */
		std::size_t UnusedRecords() const;
		/** @brief The node and geometry records it holds: the objects it mirrors. */
		std::size_t RecordCount() const { return nodes.size() + geometries.size(); }
		struct Subtree
		{
			std::vector<RE::BSGeometry*> geometries;  // identity only, never dereferenced
			std::vector<const void*> nodes;           // every other object: nodes, lights, cameras
			std::size_t keptNewer = 0;                // objects a newer capture took, which no entry names
		};
		/**
		 * @brief What a detach of a_root takes: the records at and under it. a_sequence is the detach's number (NextSequence at its hook), or
		 * 0 for all of them. A record a capture took after the hook stays, with what is under it: its object came back into the world, and a
		 * held detach can arrive after that capture. So does one whose record names another parent.
		 * A child whose own detach is still to come is listed under the root. Its detach then finds no record.
		 */
		Subtree Below(const void* a_root, std::uint64_t a_sequence) const;
		/** @brief Erases a detached subtree's records, as Below listed them. a_sequence is the detach's number, or 0. */
		void Detach(const void* a_root, const Subtree& a_subtree, std::uint64_t a_sequence);
		/** @brief The geometries whose records a detach or an eviction erased since the last call. */
		std::vector<RE::BSGeometry*> TakeDetachedGeometries() { return std::exchange(detachedGeometries, {}); }
		/**
		 * @brief The children that no record lists any more, though theirs still names the parent: taken out of a subtree outside the world
		 * that then came back without them, so no detach of theirs comes. a_round counts the pushes of the held detaches. A child is named
		 * once every detach older than the capture that dropped it has been applied. Each with that capture's number.
		 * Also the objects a capture brought back after a newer detach of theirs had been applied, at once and with the detach's number.
		 */
		std::vector<std::pair<const void*, std::uint64_t>> TakeOrphans(std::uint64_t a_round);
		/** @brief Whether a capture numbered after a_sequence took a_key's record. False for a_sequence 0. */
		bool CapturedAfter(const void* a_key, std::uint64_t a_sequence) const;
		/**
		 * @brief Drops a record whose object an event names attached out of the world. It left by no detach a hook saw, or its memory now
		 * holds another object, so it and every record under it go.
		 */
		void Evict(const void* a_key, std::string_view a_what);
		/**
		 * @brief Returns the record's type and key, with a null key when the mirror holds no record. An object out of the world has none.
		 * An update that names a skin alone goes to every geometry on it, and returns a null key. Updates apply in the order of their
		 * numbers however they are pushed: the later ones of its record go on again.
		 */
		std::pair<std::uint8_t, const void*> Update(const SceneCapture::Update& a_update);
		/** @brief Update that moves a_update's record into the replay log. Its fields, leaf, sequence and hidden site stay for other readers. */
		std::pair<std::uint8_t, const void*> UpdateTaking(SceneCapture::Update& a_update);
		/** @brief Returns a copy, since an update may change the set. */
		std::vector<const void*> PropertiesOfMaterial(const void* a_material) const;
		/** @brief Whether a mirror property names a_material. */
		bool MaterialInUse(const void* a_material) const { return propertiesByMaterial.contains(a_material); }
		/** @brief The materials whose last naming property went since the last call (detach, swap, eviction or Clear). */
		std::vector<const void*> TakeMaterialsLetGo() { return std::exchange(materialsLetGo, {}); }
		/** @brief The keys whose node, geometry, property or alpha record went since the last call. */
		std::vector<const void*> TakeRecordsLetGo() { return std::exchange(recordsLetGo, {}); }
		/**
		 * @brief The fields whose value changed since the last call in a geometry, property or alpha record the mirror already held, by
		 * Key(object, type). A capture and an update count alike, and one that wrote the value the record had does not.
		 * Not the nodes': each of their changes has an event of its own.
		 */
		FieldMap TakeChanges() { return std::exchange(changes, {}); }
		/** @brief The recorded switches that selected another child since the last call, or whose selected child became or ceased to be current. */
		std::vector<const void*> TakeSwitchesSelected() { return std::exchange(switchesSelected, {}); }
		/** @brief Whether any record has a_key. */
		bool Recorded(const void* a_key) const { return nodes.contains(a_key) || properties.contains(a_key) || alphas.contains(a_key); }
		/** @brief Calls a_visit with every geometry record's key. */
		template <class F>
		void ForEachGeometryKey(F&& a_visit) const
		{
			for (const auto& [key, record] : geometries)
				a_visit(key);
		}
		/** @brief Returns a copy, since an update may change the set. */
		std::vector<const void*> GeometriesOfSkin(const void* a_skin) const;
		struct Work
		{
			std::uint64_t replaysSkipped = 0;  // captures numbered at or after every kept update: no key looked up
			std::uint64_t replaysWalked = 0;   // captures whose keys were looked up in the kept updates
			std::uint64_t remembered = 0;      // updates kept for the replays
			std::uint64_t forgotten = 0;       // updates let go (BeginBatch)
		};
		Work TakeWork() { return std::exchange(work, {}); }
		/** @brief The newest detach numbered after a_sequence of any of a_keys, or 0. Only detaches a capture still to come can be older than. */
		std::uint64_t LeftAfter(std::span<const void* const> a_keys, std::uint64_t a_sequence) const;
		/**
		 * @brief Forgets the updates older than two batches and the detaches that no capture still to come can be older than. Everything
		 * numbered below a_floor is in the batch that begins or an earlier one.
		 */
		void BeginBatch(std::uint64_t a_floor);

		const SceneCapture::NodeRecord* Node(const void* a_key) const;
		const void* Parent(const void* a_key) const
		{
			const auto* record = Node(a_key);
			return record ? record->parent : nullptr;
		}
		const SceneCapture::GeometryRecord* Geometry(const void* a_key) const;
		const SceneCapture::PropertyRecord* Property(const void* a_key) const;
		const SceneCapture::AlphaRecord* Alpha(const void* a_key) const;
		/** @brief Null where the mirror holds no record. */
		SceneCapture::LeafView Leaf(const void* a_key) const;
		/** @brief Never reset. Pool evaluations assert it unchanged across them. */
		std::uint64_t Writes() const { return writes; }

		/**
		 * @brief A LOD gate's incoming root keeps its kHidden bit set by the gate until the flip, so the hidden test ignores that bit.
		 * Kept beside the records, since a capture replaces a record whole and the parity compares records alone.
		 */
		void SetGated(const void* a_key, bool a_gated)
		{
			++writes;
			if (a_gated)
				gated.insert(a_key);
			else
				gated.erase(a_key);
		}
		bool Gated(const void* a_key) const { return !gated.empty() && gated.contains(a_key); }

		static constexpr std::array<const char*, 4> kTypeNames{ "node", "geometry", "property", "alpha" };
		template <class Record>
		static std::string Fields(std::uint32_t a_fields)
		{
			std::string text;
			for (std::uint32_t f = 0; f < Record::kFieldCount; ++f)
				if (a_fields & (1u << f))
					text += fmt::format("{}{}", text.empty() ? "" : "+", Record::kFieldNames[f]);
			return text;
		}
		static constexpr std::size_t kTypes = 4;
		static constexpr std::uint32_t kMaxFields = 32;  // a record's fields at most (their bits)

	private:
		template <class T>
		struct Counted
		{
			T record;
			std::uint32_t uses = 0;
		};
		void Use(const void* a_property, const void* a_layer, const void* a_alpha, int a_delta);
		void ApplyCapture(const SceneCapture::Records& a_records, Prepared* a_prepared);

		ankerl::unordered_dense::map<const void*, SceneCapture::NodeRecord> nodes;
		ankerl::unordered_dense::map<const void*, SceneCapture::GeometryRecord> geometries;
		ankerl::unordered_dense::map<const void*, Counted<SceneCapture::PropertyRecord>> properties;
		ankerl::unordered_dense::map<const void*, Counted<SceneCapture::AlphaRecord>> alphas;
		FieldMap changes;
		void NoteChange(const void* a_key, std::uint8_t a_type, std::uint32_t a_fields);
		// RaceMenu's overlays share their base's skin instance, so a skin's update applies to every geometry on it.
		struct Sharers
		{
			std::vector<const void*> geometries;
			const void* partition = nullptr;  // the newest one a record of theirs took from the skin
			std::uint64_t sequence = 0;       // and that record's number
		};
		ankerl::unordered_dense::map<const void*, Sharers> geometriesBySkin;
		/**
		 * @brief A skin has one partition, which RaceMenu replaces with no event for each geometry on it. So the newest one a record took
		 * goes to the skin's other geometries, or to a_key if another one's is newer.
		 */
		void ShareSkinPartition(const void* a_key, std::uint64_t a_sequence);
		void LinkSkin(const void* a_skin, const void* a_key);
		void UnlinkSkin(const void* a_skin, const void* a_key);
		// A material's capture finds the properties that cache its alpha through this.
		ankerl::unordered_dense::map<const void*, std::vector<const void*>> propertiesByMaterial;
		std::vector<const void*> materialsLetGo;
		std::vector<const void*> recordsLetGo;
		std::vector<const void*> switchesSelected;
		std::vector<RE::BSGeometry*> detachedGeometries;
		// Children a capture's record no longer lists.
		struct Dropped
		{
			const void* child = nullptr;
			const void* parent = nullptr;
			std::uint64_t sequence = 0;  // the capture's
			std::uint64_t round = 0;     // the first TakeOrphans that saw it, 0 before
		};
		std::vector<Dropped> dropped;
		void NoteDropped(const SceneCapture::NodeRecord& a_before, const SceneCapture::NodeRecord& a_after, std::uint64_t a_sequence);
		/** @brief Puts an update's child into its slot, if the child's own record still names the node. */
		void EditChild(SceneCapture::NodeRecord& a_record, const SceneCapture::Update& a_update);
		/** @brief Takes a child that now has another parent out of a_parent's list. */
		void Unlist(const void* a_parent, const void* a_child);
		// Detached roots and the newest detach of each, kept while a capture numbered before it may still arrive.
		ankerl::unordered_dense::map<const void*, std::uint64_t> left;
		std::uint64_t leftNewest = 0;
		std::vector<std::pair<const void*, std::uint64_t>> returned;  // TakeOrphans: captures applied after a newer detach
		std::uint64_t floor = 0;                                      // BeginBatch
		void IndexMaterial(const void* a_property, const void* a_before, const void* a_after);
		// The last two batches' updates, and older ones a capture still to come may be numbered before. They are replayed onto captures
		// numbered before them. Each entry links to the previous one of its key.
		// A capture numbered at or after recentNewest replays nothing.
		struct Recent
		{
			std::uint64_t batch = 0;
			std::uintptr_t key = 0;
			std::uint64_t previous = ~0ull;
			SceneCapture::Update update;
		};
		std::deque<Recent> recent;
		std::uint64_t recentBase = 0;
		std::uint64_t recentNewest = 0;
		ankerl::unordered_dense::map<std::uintptr_t, std::uint64_t> recentLast;
		void Remember(std::uintptr_t a_key, SceneCapture::Update&& a_update);
		/** @brief Newest first. */
		void Later(std::uintptr_t a_key, std::uint64_t a_after, std::vector<const SceneCapture::Update*>& a_out) const;
		Work work;
		std::uint64_t batch = 0;
		std::uint64_t writes = 0;  // Writes()
		KeySet gated;              // SetGated
		bool replaying = false;
		std::uint64_t replayed = 0, stale = 0, superseded = 0;
		std::pair<std::uint8_t, const void*> UpdateRecord(const SceneCapture::Update& a_update);
		/** @brief Applies an update that names a skin alone to one geometry, if it still has that skin and draws by it. */
		void UpdateSharer(const SceneCapture::Update& a_update, const void* a_geometry);
		/** @brief Applies the updates of a_key's record numbered after a_after again, and a geometry's skin's, in the order of their numbers. */
		void Replay(std::uint8_t a_type, const void* a_key, std::uint64_t a_after);
		std::uint64_t applied = 0, detached = 0, updates = 0, updatesUnheld = 0;
		std::uint64_t evictions = 0, evictedRecords = 0, lightEvictions = 0;  // lights: ShadowSceneNode's queued removal, no detach
		std::string firstEviction;
		// The updates applied, by record type and field.
		std::array<std::array<std::uint64_t, kMaxFields>, kTypes> updated{};
	};

	/**
	 * @brief Visits the mirror's records under a_root depth first, a_root included, as ForEachLive does.
	 * True when a key on the way had no record. That key is passed over.
	 */
	template <class State, class Visit>
	bool ForEachMirror(const SceneMirror& a_mirror, const void* a_root, State a_state, Visit&& a_visit)
	{
		bool missing = false;
		std::vector<std::pair<const void*, State>> stack{ { a_root, std::move(a_state) } };
		while (!stack.empty()) {
			auto [key, state] = std::move(stack.back());
			stack.pop_back();
			const auto* record = a_mirror.Node(key);
			if (!record) {
				missing = true;
				continue;
			}
			State below = state;
			const Engine::Walk walk = Engine::Detail::Answer(a_visit, key, *record, std::as_const(state), below);
			if (walk == Engine::Walk::Stop)
				return missing;
			if (walk == Engine::Walk::Skip)
				continue;
			for (const void* child : record->children)
				if (child)
					stack.emplace_back(child, below);
		}
		return missing;
	}

	template <class Visit>
	bool ForEachMirror(const SceneMirror& a_mirror, const void* a_root, Visit&& a_visit)
	{
		return ForEachMirror(
			a_mirror, a_root, std::uint8_t{ 0 },
			[&](const void* a_key, const SceneCapture::NodeRecord& a_record, std::uint8_t, std::uint8_t&) { return Engine::Detail::Answer(a_visit, a_key, a_record); });
	}
}
